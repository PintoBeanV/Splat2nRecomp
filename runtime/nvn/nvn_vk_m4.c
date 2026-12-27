/* Track V, session 4 (M4, design section 5): stages, pipelines and the worker threads that make them AHEAD of the draw.
 * Included by nvn_vk_draw.c (not a build unit of its own); replaces that file's "stages" and "pipelines" sections and its
 * start-up workers of session 3.
 *
 *   - nvnProgramSetShaders (guest thread) -> nvn_vk_program_set: a copy of the program's machine code goes to the worker
 *     queue at once. A worker translates each stage (mx_translate -> glslang -> module, or the record on disk), then makes
 *     pipelines for the pair: the keys of ..\cache\vk\pipes.bin were all made at start; for a pair with no recorded key the
 *     keys are PREDICTED = the pair x the pass signatures most used so far (at most 3), triangles.
 *   - a draw looks up; when its stage or pipeline is being made by a worker it WAITS for it, when nobody makes it it makes
 *     it itself. Either way the render thread stands still at that draw: the present is late, no draw is dropped or
 *     reordered. Every such hold is counted (g_hold_*; "holds so far" in the nvn_vk_perf line).
 *   - with VK_EXT_extended_dynamic_state3 blend enable / equation / write mask, polygon mode, alpha to coverage, depth
 *     clamp and the sample mask are dynamic state, so the key is (stages, topology class, pass formats, samples, logic op,
 *     sample shading): few keys per pair, which is what makes the prediction possible.
 * One lock (g_sh_lock) guards the stage table, the pipeline table, the signature / pair tables and the job queue. */
typedef struct { uint8_t unit, dim, shadow; uint16_t binding; } VSmp;
typedef struct VStage {
    uint64_t h, hb;                                /* h: this variant (code, constants, canonical key, forced outputs); hb: code and constants only */
    int stage, code_len, ok; volatile LONG state, cp_state;      /* state: 1 being made, 2 made (ok says how it went); cp_state: compute pipeline 0 none, 1 being made, 2 made */
    uint32_t key[4], fo, in_attr, out_attr, id, cbufs, ssbos, ssbo_w, images, dep, tex_units; int uses_alpha, nsmp, cp_recorded, from_rec, fragonly, temp;      /* fragonly (session 9): handed over by a program without a vertex stage */
    VkPipeline cp; VkPipelineLayout cl; VkDescriptorSetLayout cdl[2];      /* compute stage: its pipeline */
    uint32_t local[3];
    VSmp smp[64];
    VkShaderModule mod; struct VStage *next, *next_h;
    uint64_t spvh;                                 /* Splat2nRecomp: hash of its SPIR-V = name of the GLSL dump / spv file */
    uint32_t cbneed[18]; int cbneed_ok;            /* 2026-12-15 (ubo trim): bytes of uniform buffer n the stage can read (0xffffffff: all); in memory only */
    VkPipeline lib, lib2; volatile LONG lib_state, lib2_state;      /* session 9 (SSBU_VK_GPL=2): the stage's pipeline library; lib2: a vertex stage with the empty fragment shader state */
} VStage;
#define MX_VK_VERSION 6u                        /* part of every hash: change it when mx_translate's Vulkan text or these records change */
typedef struct { uint32_t magic; int32_t stage, code_len; uint32_t key[4], fo; uint64_t spv, hb; uint32_t cbufs, ssbos, ssbo_w, images, dep, tex_units, in_attr, out_attr; int32_t uses_alpha, nsmp; VSmp smp[64]; } StageRec;
typedef struct { uint32_t magic, key[4], fo, dep, tex; uint64_t vh; } VarRec;      /* ..\cache\vk\stage\<stage>_<hb>.var: the variants of one code */
#define STAGEREC_MAGIC (0x52545356u + MX_VK_VERSION)
typedef struct { int stage, code_len, serial; const uint8_t *code, *cdata; uint32_t cdata_size, local[3], smem, lmem; } SSrc;
static CRITICAL_SECTION g_sh_lock;
static CONDITION_VARIABLE g_sh_cv, g_jq_cv;        /* g_sh_cv: something was finished; g_jq_cv: a job was queued */
/* ---- Session 12: the freeze watchdog's wait registry (nvn_vk_wd.c writes the report). Every wait of ours that has no
 * time-out, and the long ones, are entered here with the function and line that waits; the report names them. */
typedef struct { volatile LONG tid; const char *fn; int line; LONG64 since; } WdWait;
static WdWait g_wd_wait[64];
static volatile LONG64 g_wd_beat;                  /* QueryPerformanceCounter of the last present (normal or progress bar) */
static volatile LONG g_wd_where;                   /* the render thread's place in a present (1 barrier, 2 acquire, 4 present) */
static volatile LONG g_pcsave_want;                /* see pcache_save_at */
static void pcache_save_at(int where, int marker);
static volatile LONG64 g_wd_try;                 /* present attempts (one that failed or was skipped counts here, not in g_wd_beat) */
static int wd_enter(const char *fn, int line) {
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    LONG me = (LONG)GetCurrentThreadId();
    for (int i = 0; i < 64; i++) if (!g_wd_wait[i].tid && InterlockedCompareExchange(&g_wd_wait[i].tid, me, 0) == 0) { g_wd_wait[i].fn = fn; g_wd_wait[i].line = line; g_wd_wait[i].since = t.QuadPart; return i; }
    return -1;
}
static void wd_leave(int i) { if (i >= 0) g_wd_wait[i].tid = 0; }
#define WD_SLEEP(cv, lock, ms) do { int wd_i_ = wd_enter(__func__, __LINE__); SleepConditionVariableCS(cv, lock, ms); wd_leave(wd_i_); } while (0)
static VkPipelineCache g_pcache;
static LONG64 g_pw_stages, g_pw_pipes, g_pw_failed, g_pipe_miss;
#include "nvn_vk_prewarm.h"                         /* PR #33: SSBU_VK_PREWARM_PROFILE=1, the prewarm's measurements; pw_graphics / pw_compute */
#include "shader_builder.h"                        /* 2026-12-08: the background shader builder's shared status block (bld_main) */
static VStage *g_vstage[4096], *g_vh[4096];        /* by hb, by h */
static uint32_t g_vstage_ids;
static int (*g_glsl_to_spirv)(int, const char *, uint32_t **, size_t *, char *, size_t);
static void (*g_spirv_free)(uint32_t *);
enum { H_STAGE_DRAW, H_STAGE_WAIT, H_PIPE_DRAW, H_PIPE_WAIT, H_N };
static LONG64 g_hold_n[H_N], g_hold_tk[H_N], g_hold_max;
static LONG64 g_w_progs, g_w_stages, g_w_pipes, g_pred_made, g_pred_used, g_set_held, g_set_held_tk;
static void hold_note(int what, LONG64 ticks) { g_hold_n[what]++; g_hold_tk[what] += ticks; if (ticks > g_hold_max) g_hold_max = ticks; }
static int holdlog_on(void) { static int on = -1; if (on < 0) on = getenv("SSBU_VK_HOLDLOG") && atoi(getenv("SSBU_VK_HOLDLOG")); return on; }      /* session 7: a "nvn_vk_hold:" line for every stage / pipeline made at a draw */
static volatile LONG g_in_fight;
/* Session 7: the last frame that had compute dispatches. g_in_fight is per frame and some frames of a fight have none (run
 * s7fn2, frame 2072: nvnProgramSetShaders held the main thread 45 ms for background work in the middle of the countdown):
 * "in a fight" for the purpose of NOT holding a caller = a fight frame within the last 600 frames. */
static volatile LONG64 g_fight_last = -100000;
static int fight_recent(void) { return g_in_fight || nvn_front_frame_next() - g_fight_last < 600; }
static LONG64 g_var_known;
static LONG64 g_jq_queued, g_jq_done, g_bq_queued, g_bq_done;
/* SSBU_VK_HOLDLOG=1 only: when and by whom a stage's code was first handed to the workers (0 = nvnProgramSetShaders,
 * 1 = the container scan's background queue), so that a hold can say whether anyone knew the code before its draw. */
static struct { uint64_t hb; int32_t frame; int32_t origin; } g_ho[65536];
static void ho_note(uint64_t hb, int origin) {
    unsigned i = (unsigned)(hb * 0x9E3779B97F4A7C15ull >> 48);
    for (int n = 0; n < 16; n++, i = (i + 1) & 65535) { if (g_ho[i].hb == hb) return; if (!g_ho[i].hb) { g_ho[i].hb = hb; g_ho[i].frame = (int32_t)nvn_front_frame_next(); g_ho[i].origin = origin; return; } }
}
static const char *ho_text(uint64_t hb) {
    static char b[96];
    unsigned i = (unsigned)(hb * 0x9E3779B97F4A7C15ull >> 48);
    for (int n = 0; n < 16; n++, i = (i + 1) & 65535) if (g_ho[i].hb == hb) { snprintf(b, sizeof b, "code first handed over at frame %d by %s", g_ho[i].frame, g_ho[i].origin == 2 ? "the preparation" : g_ho[i].origin ? "the container scan" : "nvnProgramSetShaders"); return b; }
    return "code never handed over before this draw";
}
static uint64_t fnv(uint64_t h, const void *p, size_t n) { const uint8_t *b = p; for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001B3ULL; return h; }
/* Session 7: the cache folder. SSBU_VK_CACHE=<folder> (tests: a first run on a cache of one's own, without touching the
 * shared ..\cache\vk); first called on the starting thread, before the workers exist. */
static void vkc_seed(const char *d);
static const char *vkc_dir(void) {
    static char d[200];
    if (!d[0]) { const char *e = getenv("SSBU_VK_CACHE"); snprintf(d, sizeof d, "%s", e && e[0] ? e : "cache/vk"); vkc_seed(d); }
    return d;
}
/* 2026-12-27 (perf pass, E091): THE SEED LIST. A new PC has no pipes.bin, so the first visit of every place made its
 * pipelines in play (5-7 fps on Hero level 24). The release ships the developers' list (pipeline keys + stage variant
 * hashes only: no game code or data) in <exe folder>\assets\vk_seed\; when the cache has no list yet it is copied in, and
 * the start-up workers make those pipelines ahead (test: 16477 in 25 s with an empty driver cache, level 24 replay 3.2 %
 * dip frames instead of 93 %). A list entry whose stages this PC has no record of is skipped (made at the draw, as
 * before). SSBU_VK_SEED=0: no seed (a true first run). */
static void vkc_seed(const char *d) {
    const char *off = getenv("SSBU_VK_SEED");
    if (off && !atoi(off)) return;
    char exe[MAX_PATH]; DWORD n = GetModuleFileNameA(NULL, exe, MAX_PATH);
    char *sl = n ? strrchr(exe, '\\') : NULL; if (!sl) return; *sl = 0;
    static const char *const files[] = {"pipes.bin", "pipes_novi.bin", "pipes_hot.bin", "drawn_hb.bin"};
    int copied = 0;
    for (int i = 0; i < 4; i++) {
        char src[MAX_PATH + 40], dst[260];
        snprintf(src, sizeof src, "%s\\assets\\vk_seed\\%s", exe, files[i]); snprintf(dst, sizeof dst, "%s/%s", d, files[i]);
        if (GetFileAttributesA(src) == INVALID_FILE_ATTRIBUTES || GetFileAttributesA(dst) != INVALID_FILE_ATTRIBUTES) continue;
        CreateDirectoryA("cache", NULL); CreateDirectoryA(d, NULL);
        if (CopyFileA(src, dst, TRUE)) copied++;
    }
    if (copied) printf("nvn_vk: %d seed list file(s) copied into %s from assets\\vk_seed (a new PC: pipelines are made ahead from the start)\n", copied, d);
}
static const char *vkc_file(const char *name) { static char p[4][260]; static LONG i; char *b = p[InterlockedIncrement(&i) & 3]; snprintf(b, 260, "%s/%s", vkc_dir(), name); return b; }
static void compute_pipe_make(VStage *v);
static uint64_t g_spv_unused;
static int g_offline;                              /* --prepare-shaders: stages are translated and written to ..\cache\vk, no Vulkan device exists */
static PFN_vkCmdSetColorBlendEnableEXT vkCmdSetColorBlendEnableEXT;
static PFN_vkCmdSetColorBlendEquationEXT vkCmdSetColorBlendEquationEXT;
static PFN_vkCmdSetColorWriteMaskEXT vkCmdSetColorWriteMaskEXT;
static PFN_vkCmdSetPolygonModeEXT vkCmdSetPolygonModeEXT;
static PFN_vkCmdSetAlphaToCoverageEnableEXT vkCmdSetAlphaToCoverageEnableEXT;
static PFN_vkCmdSetDepthClampEnableEXT vkCmdSetDepthClampEnableEXT;
static PFN_vkCmdSetSampleMaskEXT vkCmdSetSampleMaskEXT;

/* ---------------------------------------------------------------- stages: machine code -> Vulkan GLSL -> SPIR-V -> module */
static int ssrc_of(SSrc *o, const Prog *p, int s) {
    const Stage *st = &p->st[s];
    memset(o, 0, sizeof *o);
    if (!st->code || st->code_len <= 0) return 0;
    o->stage = s; o->code = st->code; o->code_len = st->code_len; o->serial = p->serial;
    if (st->ctl[3] && st->ctl[4]) { o->cdata = st->code - (s == 5 ? 0 : 0x30) + st->ctl[4]; o->cdata_size = st->ctl[3]; }      /* a compute stage has no program header */
    memcpy(o->local, st->local, sizeof o->local); o->smem = st->smem_bytes; o->lmem = st->lmem_bytes;
    return 1;
}
static uint64_t ssrc_hb(const SSrc *o) {
    uint32_t ver = MX_VK_VERSION + 1000u * mx_translate_variant();
    uint64_t h = fnv(0xcbf29ce484222325ULL ^ (uint64_t)o->stage, o->code, (size_t)o->code_len);
    if (o->stage == 5) { h = fnv(h, o->local, sizeof o->local); h = fnv(h, &o->smem, 4); h = fnv(h, &o->lmem, 4); }
    if (o->cdata) h = fnv(h ^ o->cdata_size, o->cdata, o->cdata_size);
    if (o->stage == 1 && RS_TR) h = fnv(h, "rs1", 3);      /* track O: the fragment stages of a run with an internal resolution scale are another translation (MxIn.screen_scale); at 1.0 the hash is the one it always was */
    if ((o->stage == 0 || o->stage == 1) && ryu_wanted()) h = fnv(h, o->stage == 0 && !getenv("SPLAT_RYU_ATTRS_OLD") ? "ryu3" : "ryu2", 4);      /* ryu3 (2026-11-29, E035): vertex stages with typed integer inputs */      /* the shader helper's stages: records of their own (ryu2: DebugMode output; the optimised GLSL has float - bool errors) */
    return fnv(h, &ver, 4);
}
/* 2026-12-16 (ubo trim, PERF_PLAN step 6): what each storage-buffer binding of a SPIR-V module can read, worked out when the
 * module is made (any thread, words already in memory) instead of at the stage's first draw (file read + scan on the render
 * thread, ~0.4 ms a stage: up to ~100 ms in the first frames after a load). Per module: up to 32 (binding, bytes) pairs;
 * bytes 0xffffffff = all of it (a computed index or another use). Kept in memory by SPIR-V hash. */
#define SPN_SLOTS (1u << 15)
typedef struct { uint64_t h; uint8_t n; uint8_t bd[32]; uint32_t need[32]; } SpvNeed;
static SpvNeed *g_spn; static SRWLOCK g_spn_lock = SRWLOCK_INIT; static LONG64 g_spn_notes, g_spn_full;
static void spv_need_scan(const uint32_t *w, size_t nw, SpvNeed *o) {
    o->n = 0;
    if (nw < 5 || w[0] != 0x07230203 || w[3] > (1u << 22)) { o->n = 255; return; }      /* 255: unknown (no trim) */
    uint32_t bound = w[3];
    int32_t *cval = malloc(sizeof *cval * bound); uint8_t *isc = calloc(bound, 1); int16_t *bix = malloc(sizeof *bix * bound);      /* variable id -> index in o */
    int32_t maxi[32]; uint8_t full[32] = {0}, any[32] = {0};
    if (!cval || !isc || !bix) { free(cval); free(isc); free(bix); o->n = 255; return; }
    for (uint32_t i = 0; i < bound; i++) bix[i] = -1;
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > nw) break;
        if (op == 43 && len == 4 && w[i + 2] < bound) { cval[w[i + 2]] = (int32_t)w[i + 3]; isc[w[i + 2]] = 1; }
        if (op == 71 && len == 4 && w[i + 2] == 33 && w[i + 1] < bound && w[i + 3] < 256 && bix[w[i + 1]] < 0) {      /* OpDecorate id Binding b */
            if (o->n >= 32) { free(cval); free(isc); free(bix); o->n = 255; return; }
            bix[w[i + 1]] = o->n; o->bd[o->n] = (uint8_t)w[i + 3]; maxi[o->n] = -1; o->n++;
        }
        i += len;
    }
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > nw) break;
        if (op == 5 || op == 6 || op == 15 || op == 59 || op == 71 || op == 72 || op == 332 || op == 5632 || op == 5633) { i += len; continue; }
        if ((op == 65 || op == 66) && len >= 4 && w[i + 3] < bound && bix[w[i + 3]] >= 0) {
            int n = bix[w[i + 3]];
            any[n] = 1;
            if (len == 6 && w[i + 4] < bound && w[i + 5] < bound && isc[w[i + 4]] && cval[w[i + 4]] == 0 && isc[w[i + 5]] && cval[w[i + 5]] >= 0) { if (cval[w[i + 5]] > maxi[n]) maxi[n] = cval[w[i + 5]]; }
            else full[n] = 1;
            for (uint32_t k = 4; k < len; k++) if (w[i + k] < bound && bix[w[i + k]] >= 0) full[bix[w[i + k]]] = 1;
            i += len; continue;
        }
        for (uint32_t k = 1; k < len; k++) if (w[i + k] < bound && bix[w[i + k]] >= 0) { full[bix[w[i + k]]] = 1; any[bix[w[i + k]]] = 1; }
        i += len;
    }
    for (int n = 0; n < o->n; n++) o->need[n] = full[n] ? 0xffffffffu : !any[n] ? 16u : ((uint32_t)(maxi[n] + 1) * 4u + 15u) & ~15u;
    free(cval); free(isc); free(bix);
}
static void spv_need_note(uint64_t h, const uint32_t *w, size_t nw) {      /* any thread */
    if (!h || (getenv("SPLAT_UBO_TRIM") && *getenv("SPLAT_UBO_TRIM") == '0')) return;
    SpvNeed e; e.h = h; spv_need_scan(w, nw, &e);
    AcquireSRWLockExclusive(&g_spn_lock);
    if (!g_spn) g_spn = calloc(SPN_SLOTS, sizeof *g_spn);
    if (g_spn && g_spn_notes < SPN_SLOTS * 3 / 4) {
        unsigned k = (unsigned)(h * 0x9E3779B97F4A7C15ULL >> 49);
        while (g_spn[k].h && g_spn[k].h != h) k = (k + 1) & (SPN_SLOTS - 1);
        if (!g_spn[k].h) g_spn_notes++;
        g_spn[k] = e;
    } else g_spn_full++;
    ReleaseSRWLockExclusive(&g_spn_lock);
}
static int spv_need_get(uint64_t h, SpvNeed *o) {      /* 1 = found */
    int ok = 0;
    AcquireSRWLockShared(&g_spn_lock);
    if (g_spn && h) { unsigned k = (unsigned)(h * 0x9E3779B97F4A7C15ULL >> 49); while (g_spn[k].h && g_spn[k].h != h) k = (k + 1) & (SPN_SLOTS - 1); if (g_spn[k].h == h) { *o = g_spn[k]; ok = 1; } }
    ReleaseSRWLockShared(&g_spn_lock);
    return ok;
}
static VkShaderModule module_from_spv(uint64_t h) {              /* any thread; NULL when the file is not there */
    char path[128];
    VkShaderModule mod = NULL;
    snprintf(path, sizeof path, "%s/spv/%016llx.spv", vkc_dir(), (unsigned long long)h);
    LONG64 pt = g_pw_profile ? tk() : 0;           /* PR #33: SSBU_VK_PREWARM_PROFILE=1, history workers only */
    FILE *fp = fopen(path, "rb");
    if (!fp) { if (g_pw_profile) { g_pw_profile->spv_ticks += tk() - pt; g_pw_profile->spvs++; } return NULL; }
    if (g_offline) { fclose(fp); return (VkShaderModule)(uintptr_t)1; }      /* --prepare-shaders: no device; the file being there is all that is asked */
    fseek(fp, 0, SEEK_END); long n = ftell(fp); fseek(fp, 0, SEEK_SET);
    uint32_t *words = n > 20 && n % 4 == 0 ? malloc((size_t)n) : NULL;
    if (words && fread(words, 1, (size_t)n, fp) == (size_t)n && words[0] == 0x07230203) {
        LONG64 pm = g_pw_profile ? tk() : 0;
        if (g_pw_profile) { g_pw_profile->spv_ticks += pm - pt; g_pw_profile->spvs++; g_pw_profile->bytes += n; }
        VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        ci.codeSize = (size_t)n; ci.pCode = words;
        if (vkCreateShaderModule(V.device, &ci, NULL, &mod) != VK_SUCCESS) mod = NULL;
        else spv_need_note(h, words, (size_t)n / 4);
        if (g_pw_profile) { g_pw_profile->module_ticks += tk() - pm; g_pw_profile->modules++; }
    } else if (g_pw_profile) { g_pw_profile->spv_ticks += tk() - pt; g_pw_profile->spvs++; }
    free(words); fclose(fp);
    return mod;
}
void glsl_dump(const char *what, uint64_t h, const char *glsl);      /* Splat2nRecomp: nvn_vk_draw.c */
static VkShaderModule module_from_glsl(int stage, const char *glsl, const char *what, uint64_t *spv_hash) {      /* any thread */
    char path[128], log[2000];
    uint32_t *words = NULL;
    size_t count = 0;
    VkShaderModule mod = NULL;
    uint64_t h = fnv(0xcbf29ce484222325ULL ^ (uint64_t)stage ^ 0x5601, glsl, strlen(glsl));
    *spv_hash = h; glsl_dump(what, h, glsl);
    /* TEST aid (2026-11-28, E024): SPLAT_NAN_PROBE=<spv hash>: that stage writes NaN outputs as bright magenta instead of
     * 0 (the SPLAT_FRAG_FINITE text), so a NaN shows on screen. Needs a translation (SPLAT_GLSL_DUMP + SSBU_VK_PREWARM=0). */
    char *probe = NULL;
    {   const char *e = getenv("SPLAT_NAN_PROBE"), *pat = "vec4(0.0), isnan(", *rep = "vec4(64.0, 0.0, 64.0, 1.0), isnan(";
        if (e && strtoull(e, NULL, 16) == h && (probe = malloc(strlen(glsl) * 2 + 64)) != NULL) {
            char *o = probe; int n = 0;
            for (const char *s = glsl; *s; ) { if (!strncmp(s, pat, strlen(pat))) { o += sprintf(o, "%s", rep); s += strlen(pat); n++; } else *o++ = *s++; }
            *o = 0; glsl = probe; h = fnv(0xcbf29ce484222325ULL ^ (uint64_t)stage ^ 0x5601, glsl, strlen(glsl));
            printf("nvn_vk: SPLAT_NAN_PROBE: %s patched (%d outputs), new spv %016llx\n", what, n, (unsigned long long)h); fflush(stdout);
        }
    }
    /* TEST aid (E024): SPLAT_GLSL_TINT=<hash>,<hash>,..: the n-th listed stage paints a flat colour (red, green, blue,
     * yellow, magenta, cyan, white, orange): which shader draws what. */
    {   const char *e = getenv("SPLAT_GLSL_TINT"), *pat = "frag0 = vec4(F(r0), F(r1), F(r2), F(r3));";
        static const char *const col[8] = {"1.0, 0.0, 0.0", "0.0, 1.0, 0.0", "0.0, 0.0, 1.0", "1.0, 1.0, 0.0", "1.0, 0.0, 1.0", "0.0, 1.0, 1.0", "1.0, 1.0, 1.0", "1.0, 0.5, 0.0"};
        int k = 0;
        for (const char *s = e; !probe && s && *s && k < 8; k++) {
            if (strtoull(s, NULL, 16) == h && (probe = malloc(strlen(glsl) * 2 + 64)) != NULL) {
                char *o = probe; int n = 0;
                for (const char *t = glsl; *t; ) { if (!strncmp(t, pat, strlen(pat))) { o += sprintf(o, "frag0 = vec4(%s, F(r3));", col[k]); t += strlen(pat); n++; } else *o++ = *t++; }
                *o = 0; glsl = probe; h = fnv(0xcbf29ce484222325ULL ^ (uint64_t)stage ^ 0x5601, glsl, strlen(glsl));
                printf("nvn_vk: SPLAT_GLSL_TINT: %s tinted with colour %d (%d outputs)\n", what, k, n); fflush(stdout);
            }
            s = strchr(s, ','); if (s) s++;
        }
    }
    /* TEST aid (E024): SPLAT_GLSL_OVERRIDE=<spv hash>=<file>: that stage is compiled from the file instead (a hand-edited
     * SPLAT_GLSL_DUMP text, e.g. writing an intermediate value as the colour). Same translation needs as SPLAT_NAN_PROBE. */
    {   const char *e = getenv("SPLAT_GLSL_OVERRIDE"), *eq = NULL;      /* 2026-11-28: a list, <hash>=<file>;<hash>=<file>;... */
        char ofile[400] = "";
        for (const char *t = e; t && *t && !probe; ) {
            const char *end = strchr(t, ';'); size_t len = end ? (size_t)(end - t) : strlen(t);
            const char *q = memchr(t, '=', len);
            if (q && strtoull(t, NULL, 16) == h && (size_t)(t + len - q - 1) < sizeof ofile) { memcpy(ofile, q + 1, (size_t)(t + len - q - 1)); ofile[t + len - q - 1] = 0; eq = ofile - 1; break; }
            t = end ? end + 1 : NULL;
        }
        {   const char *dir = getenv("SPLAT_GLSL_DIR");          /* 2026-11-28: <dir>/<spv hash>.glsl, when there, replaces the stage
                                                                  * (tools/32_ryu_batch.py: Ryujinx translations of our machine code) */
            if (!probe && !eq && dir) { snprintf(ofile, sizeof ofile, "%s/%016llx.glsl", dir, (unsigned long long)h);
                                        if (GetFileAttributesA(ofile) != INVALID_FILE_ATTRIBUTES) eq = ofile - 1; } }
        if (!probe && eq) {
            FILE *of = fopen(eq + 1, "rb"); long n = 0;
            if (of) { fseek(of, 0, SEEK_END); n = ftell(of); fseek(of, 0, SEEK_SET); }
            if (of && n > 0 && (probe = malloc((size_t)n + 1)) != NULL) {
                probe[fread(probe, 1, (size_t)n, of)] = 0; glsl = probe;
                h = fnv(0xcbf29ce484222325ULL ^ (uint64_t)stage ^ 0x5601, glsl, strlen(glsl));
                printf("nvn_vk: SPLAT_GLSL_OVERRIDE: %s from %s, new spv %016llx\n", what, eq + 1, (unsigned long long)h); fflush(stdout);
            } else { printf("nvn_vk: SPLAT_GLSL_OVERRIDE: %s cannot be read\n", eq + 1); fflush(stdout); }
            if (of) fclose(of);
        }
    }
    if (!probe && (mod = module_from_spv(h)) != NULL) { InterlockedIncrement64(&R.modules); return mod; }
    int spv_ok = g_glsl_to_spirv(stage, glsl, &words, &count, log, sizeof log);
    free(probe);
    if (!spv_ok) { printf("nvn_vk: %s: glslang rejected the translated text: %s\n", what, log); fflush(stdout); return NULL; }
    snprintf(path, sizeof path, "%s/spv/%016llx.spv", vkc_dir(), (unsigned long long)h);
    FILE *fp = fopen(path, "wb");
    if (fp) { fwrite(words, 4, count, fp); fclose(fp); }
    if (g_offline) { g_spirv_free(words); InterlockedIncrement64(&R.modules); return (VkShaderModule)(uintptr_t)1; }
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = count * 4; ci.pCode = words;
    VKC(vkCreateShaderModule(V.device, &ci, NULL, &mod));
    spv_need_note(h, words, count);
    g_spirv_free(words);
    InterlockedIncrement64(&R.modules);
    return mod;
}
static int stage_rec_read(int s, uint64_t vh, StageRec *r) {
    char path[128];
    snprintf(path, sizeof path, "%s/stage/%d_%016llx.st", vkc_dir(), s, (unsigned long long)vh);
    LONG64 pt = g_pw_profile ? tk() : 0;           /* PR #33: SSBU_VK_PREWARM_PROFILE=1, history workers only */
    FILE *fp = fopen(path, "rb");
    if (!fp) { if (g_pw_profile) { g_pw_profile->record_ticks += tk() - pt; g_pw_profile->records++; } return 0; }
    size_t got = fread(r, 1, sizeof *r, fp);
    fclose(fp);
    if (g_pw_profile) { g_pw_profile->record_ticks += tk() - pt; g_pw_profile->records++; }
    return got == sizeof *r && r->magic == STAGEREC_MAGIC && r->stage == s && r->nsmp >= 0 && r->nsmp <= 64;
}
static void vstage_from_rec(VStage *v, const StageRec *r, uint64_t vh, VkShaderModule mod) {
    v->spvh = r->spv;
    v->h = vh; v->hb = r->hb; v->code_len = r->code_len; memcpy(v->key, r->key, 16); v->fo = r->fo;
    v->cbufs = r->cbufs; v->ssbos = r->ssbos; v->ssbo_w = r->ssbo_w; v->images = r->images; v->dep = r->dep; v->tex_units = r->tex_units; v->in_attr = r->in_attr; v->out_attr = r->out_attr;
    v->uses_alpha = r->uses_alpha; v->nsmp = r->nsmp; memcpy(v->smp, r->smp, sizeof v->smp);
    v->mod = mod; v->ok = 1;
}
static int key_fits(int s, const uint32_t *want, const uint32_t *have, uint32_t dep, uint32_t tex) {
    uint32_t da = s == 0 ? dep | dep << 16 : 0;      /* 2026-10-20: bit 16 + n of key[0] = attribute n decoded from A2B10G10R10 SNORM (records made before carry no such bits) */
    return !((want[0] ^ have[0]) & da) && !((want[1] ^ have[1]) & da) && !((want[2] ^ have[2]) & tex) && !((want[3] ^ have[3]) & tex);
}
/* g_sh_lock held. The variant of this code that serves `key` (compared under the variant's own masks: a stage that reads no
 * integer attribute and no integer texture has ONE variant whatever the draw's state is). *busy: a variant of the same code
 * still in the making, whose masks are not known yet. */
static VStage *vstage_find(uint64_t hb, int s, int code_len, const uint32_t *key, uint32_t fo, VStage **busy) {
    *busy = NULL;
    for (VStage *v = g_vstage[hb & 4095]; v; v = v->next) {
        if (v->hb != hb || v->stage != s || v->code_len != code_len || v->fo != fo) continue;
        if (v->state < 2) { if (!memcmp(v->key, key, 16)) return v; *busy = v; continue; }
        if (key_fits(s, key, v->key, v->dep, v->tex_units)) return v;
    }
    return NULL;
}
static VStage *vstage_new(uint64_t hb, int s, int code_len, const uint32_t *key, uint32_t fo) {      /* g_sh_lock held */
    VStage *v = calloc(1, sizeof *v);
    v->hb = hb; v->stage = s; v->code_len = code_len; memcpy(v->key, key, 16); v->fo = fo; v->id = ++g_vstage_ids; v->state = 1;
    v->next = g_vstage[hb & 4095]; g_vstage[hb & 4095] = v;
    return v;
}
/* Any thread, no lock: fills v (in the table, state 1) from its record on disk, else with the translator and glslang. */
static void vstage_build(VStage *v, const SSrc *src) {
    int s = v->stage, done = 0;
    char path[128];
    StageRec r;
    snprintf(path, sizeof path, "%s/stage/%d_%016llx.var", vkc_dir(), s, (unsigned long long)v->hb);
    FILE *fp = getenv("SPLAT_GLSL_DUMP") || getenv("SPLAT_NAN_PROBE") || getenv("SPLAT_GLSL_OVERRIDE") || getenv("SPLAT_GLSL_DIR") || getenv("SPLAT_GLSL_TINT") ? NULL : fopen(path, "rb");      /* Splat2nRecomp: dumping/probing = translate again (SPIR-V still cached by its hash) */
    if (fp) {
        VarRec e;
        while (!done && fread(&e, 1, sizeof e, fp) == sizeof e) {
            VkShaderModule mod;
            if (e.magic != STAGEREC_MAGIC || e.fo != v->fo || !key_fits(s, v->key, e.key, e.dep, e.tex)) continue;
            if (stage_rec_read(s, e.vh, &r) && (mod = module_from_spv(r.spv)) != NULL) { vstage_from_rec(v, &r, e.vh, mod); v->from_rec = 1; InterlockedIncrement64(&R.modules); done = 1; }
        }
        fclose(fp);
    }
    if (!done) {
        MxIn in;
        MxOut out;
        char what[64];
        memset(&in, 0, sizeof in); memset(&out, 0, sizeof out);
        in.stage = s; in.code = src->code; in.code_len = src->code_len; in.cdata = src->cdata; in.cdata_size = src->cdata ? src->cdata_size : 0;
        in.int_attrs = v->key[0]; in.sint_attrs = v->key[1]; in.int_tex = v->key[2]; in.sint_tex = v->key[3]; in.force_out = v->fo;
        in.depth_minus_w = s == 0 && (nvn_front_clip_modes() >> 8) == 0;      /* Splat2nRecomp: NVN depth mode NEAR_IS_MINUS_W */
        in.target = 1; in.binding_base = 40u * (unsigned)s; in.ssbo_base = 40u * (unsigned)s + 20; in.tex_base = 40u * (unsigned)s; in.image_base = 40u * (unsigned)s + 32; in.wmask_binding = 40u * (unsigned)s + 38;
        if (s == 5) {                              /* compute has a layout of its own (design, section 4): the bindings of stage 0 */
            in.binding_base = 0; in.ssbo_base = 20; in.tex_base = 0; in.image_base = 32; in.wmask_binding = 38; in.track_writes = 1;
            memcpy(in.local_size, src->local, sizeof in.local_size); in.smem_bytes = src->smem; in.lmem_bytes = src->lmem;
        }
        snprintf(what, sizeof what, "program #%d %s stage", src->serial, s == 5 ? "compute" : s ? "fragment" : "vertex");
        if (s == 1 && RS_TR) in.screen_scale = 1;
        if (!mx_translate(&in, &out)) { printf("nvn_vk: %s: machine code not translated: %s\n", what, out.why); fflush(stdout); }
        else {
            uint64_t spv_hash = 0;
            if (in.screen_scale) { InterlockedIncrement64(&g_rs_stages); if (strstr(out.glsl, "mx_fcs)")) InterlockedIncrement64(&g_rs_fcs); if (strstr(out.glsl, "mx_tf(")) InterlockedIncrement64(&g_rs_tf); }
            char *rg = (s == 0 || s == 1) && ryu_wants_text(out.glsl) ? ryu_translate(s, src->code, src->code_len, s == 0 && in.depth_minus_w, what) : NULL;
            if (rg && s == 0 && !getenv("SPLAT_RYU_ATTRS_OLD")) rg = ryu_fix_attrs(rg, in.int_attrs, in.sint_attrs);      /* E035: integer / packed inputs */
            v->mod = module_from_glsl(s, rg ? rg : out.glsl, what, &spv_hash); v->spvh = spv_hash;
            if (rg && !v->mod) {                       /* glslang or the driver refused the helper's text: ours */
                InterlockedIncrement64(&g_ryu_fail); printf("nvn_vk_ryu: %s: the helper's text was refused, mx_translate's used\n", what); fflush(stdout);
                v->mod = module_from_glsl(s, out.glsl, what, &spv_hash); v->spvh = spv_hash;
            }
            free(rg);
            {   const char *dd = getenv("SPLAT_GLSL_DUMP");      /* Splat2nRecomp 2026-11-28: the machine code too (header + code), for
                                                                  * Ryujinx.ShaderTools (refs/ryujinx-src) to translate the same stage */
                if (dd && s != 5) { char rp[400]; snprintf(rp, sizeof rp, "%s/raw_%016llx.bin", dd, (unsigned long long)spv_hash);
                                    FILE *rf = fopen(rp, "wb"); if (rf) { fwrite(src->code, 1, (size_t)src->code_len, rf); fclose(rf); } } }
            v->cbufs = out.cbufs; v->ssbos = out.ssbos; v->ssbo_w = out.ssbo_written; v->images = out.images; v->in_attr = out.in_attr; v->out_attr = out.out_attr;
            v->dep = s == 0 ? out.int_dep : 0; v->tex_units = out.tex_units; v->uses_alpha = out.uses_alpha; v->nsmp = out.nsmp;
            for (int i = 0; i < out.nsmp && i < 64; i++) {
                const char *ty = out.smp[i].type;
                int arr = strstr(ty, "Array") != NULL, dim = strstr(ty, "Cube") ? (arr ? DIM_CUBEA : DIM_CUBE) : strstr(ty, "3D") ? DIM_3D : strstr(ty, "1D") ? (arr ? DIM_1DA : DIM_1D) : (arr ? DIM_2DA : DIM_2D);
                if (strstr(ty, "MS") || strstr(ty, "Rect") || strstr(ty, "Buffer")) { static char msg[96]; snprintf(msg, sizeof msg, "a shader sampler of type %s", ty); nvn_vk_missing(msg); }
                v->smp[i].unit = out.smp[i].unit; v->smp[i].dim = (uint8_t)dim; v->smp[i].shadow = out.smp[i].shadow; v->smp[i].binding = out.smp[i].binding;
            }
            free(out.glsl);
            v->ok = v->mod != NULL;
            if (v->ok) {                           /* the canonical key: only the bits the code looks at */
                VarRec e;
                v->key[0] &= v->dep; v->key[1] &= v->dep; v->key[2] &= v->tex_units; v->key[3] &= v->tex_units;
                v->h = fnv(fnv(v->hb, v->key, 16), &v->fo, 4);
                memset(&r, 0, sizeof r);
                r.magic = STAGEREC_MAGIC; r.stage = s; r.code_len = v->code_len; memcpy(r.key, v->key, 16); r.fo = v->fo; r.spv = spv_hash; r.hb = v->hb;
                r.cbufs = v->cbufs; r.ssbos = v->ssbos; r.ssbo_w = v->ssbo_w; r.images = v->images; r.dep = v->dep; r.tex_units = v->tex_units; r.in_attr = v->in_attr; r.out_attr = v->out_attr;
                r.uses_alpha = v->uses_alpha; r.nsmp = v->nsmp; memcpy(r.smp, v->smp, sizeof r.smp);
                snprintf(path, sizeof path, "%s/stage/%d_%016llx.st", vkc_dir(), s, (unsigned long long)v->h);
                if ((fp = fopen(path, "wb")) != NULL) { fwrite(&r, 1, sizeof r, fp); fclose(fp); }
                memset(&e, 0, sizeof e);
                e.magic = STAGEREC_MAGIC; memcpy(e.key, v->key, 16); e.fo = v->fo; e.dep = v->dep; e.tex = v->tex_units; e.vh = v->h;
                snprintf(path, sizeof path, "%s/stage/%d_%016llx.var", vkc_dir(), s, (unsigned long long)v->hb);
                if ((fp = fopen(path, "ab")) != NULL) { fwrite(&e, 1, sizeof e, fp); fclose(fp); }
            }
        }
    }
    EnterCriticalSection(&g_sh_lock);
    if (v->ok && !v->temp) { v->next_h = g_vh[v->h & 4095]; g_vh[v->h & 4095] = v; }      /* temp (session 10): a stage of the preparation that is in no table */
    v->state = 2;
    WakeAllConditionVariable(&g_sh_cv);
    LeaveCriticalSection(&g_sh_lock);
}
/* Any thread: the variant of this code for (key, fo). *how: 0 it was there, 1 made by this call, 2 waited for the thread
 * that was making it. */
static void workers_boost(void);
static VStage *stage_ensure(const SSrc *src, uint64_t hb, const uint32_t *key, uint32_t fo, int *how) {
    VStage *v, *busy;
    *how = 0;
    EnterCriticalSection(&g_sh_lock);
    for (;;) {
        v = vstage_find(hb, src->stage, src->code_len, key, fo, &busy);
        if (v && v->state == 2) break;
        if (!v) v = busy;
        if (v) { if (!*how) { *how = 2; workers_boost(); } while (v->state < 2) WD_SLEEP(&g_sh_cv, &g_sh_lock, INFINITE); continue; }
        v = vstage_new(hb, src->stage, src->code_len, key, fo);
        LeaveCriticalSection(&g_sh_lock);
        vstage_build(v, src);
        *how = 1;
        EnterCriticalSection(&g_sh_lock);
    }
    LeaveCriticalSection(&g_sh_lock);
    return v;
}
/* Render thread, at a draw or dispatch. */
/* ---- Session 9: shader_wait = skip (graphics.ini; SSBU_VK_NOHOLD=1 / =0 wins). What emulators call asynchronous shader
 * compilation: near a fight (fight_recent) a draw whose stage or pipeline is not ready is NOT waited for: the draw is left
 * out, a worker makes what was missing, and the draw appears in a later frame. Every draw left out is counted
 * ("nvn_vk_skip:" lines, "nvn_vk_skipf:" per frame, total at exit). Compute stages (skinning) are never skipped. Off by
 * default: the picture is wrong for the frames in which something is left out. */
static int skip_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("SSBU_VK_NOHOLD"); on = e ? atoi(e) != 0 : gfx_options()->shader_skip; } return on; }
static int fight_recent(void);
/* Splat2nRecomp: no "fight" here. SPLAT_ASYNC_SHADERS=1: always leave out a draw whose stage or pipeline is not made yet (a
 * worker makes it) instead of waiting. Off by default (the owner's call, 2026-11-25: wait once, with the counter in the
 * window title, rather than play with missing draws; skipping left the tutorial level blue) */
static int async_shaders(void) { static int a = -1; if (a < 0) { const char *e = getenv("SPLAT_ASYNC_SHADERS"); a = e ? atoi(e) != 0 : 0; } return a; }
static int skip_active(void) { return async_shaders() || (skip_on() && fight_recent()); }
static LONG64 g_skip_n, g_skip_frames, g_skip_fr_n, g_skip_stage, g_skip_pipe;
static __declspec(thread) int g_skip_flag;                          /* set by vstage_get when it returned NULL because the stage is being made */
static void skip_queue_stage(const SSrc *src, const uint32_t *key, uint32_t fo);
static void skip_note(int what, uint64_t vh, uint64_t fh) {
    g_skip_n++; g_skip_fr_n++; if (what) g_skip_pipe++; else g_skip_stage++;
    { static int nl; if (nl++ < 600) printf("nvn_vk_skip: frame %lld: a draw left out, its %s was not ready: vertex code %016llx, fragment code %016llx\n", (long long)nvn_front_frame_next(), what ? "pipeline (stage library or link)" : "stage", (unsigned long long)vh, (unsigned long long)fh); }
}
static DWORD g_render_tid;                         /* (tentative; defined again below) */
static DWORD g_rec_tid;                            /* MTREC: the record thread (0: none) */
static int rt_side(void) { DWORD t = GetCurrentThreadId(); return t == g_render_tid || (g_rec_tid && t == g_rec_tid); }      /* the render thread or the record thread (a draw is being recorded) */
static void area_draw_wait(void);                  /* Splat2nRecomp 2026-12-07 (with the area mode, further down) */
static VStage *vstage_get(Prog *p, int s, const uint32_t *key, uint32_t fo) {
    Stage *st = &p->st[s];
    VStage *v = st->vk;
    SSrc src;
    int how;
    if (!st->code) return NULL;
    if (v && v->state == 2 && v->fo == fo && key_fits(s, key, v->key, v->dep, v->tex_units)) return v->ok ? v : NULL;
    if (!ssrc_of(&src, p, s)) return NULL;
    if (rt_side()) area_draw_wait();      /* Splat2nRecomp 2026-12-07: a stage not ready for this draw while a newly loaded area's work runs: that work first (run 6: the look-ahead's workers made the stages, the render thread waited for them in the middle of the Plaza's cutscene) */
    if (s != 5 && skip_active()) {                 /* shader_wait = skip: only what is ready */
        VStage *busy = NULL;
        uint64_t hb = ssrc_hb(&src);
        EnterCriticalSection(&g_sh_lock);
        v = vstage_find(hb, src.stage, src.code_len, key, fo, &busy);
        int ready = v && v->state == 2;
        LeaveCriticalSection(&g_sh_lock);
        if (!ready) { if (!v && !busy) skip_queue_stage(&src, key, fo); g_skip_flag = 1; skip_note(0, s ? 0 : hb, s ? hb : 0); return NULL; }
    }
    LONG64 t0 = tk();
    v = stage_ensure(&src, ssrc_hb(&src), key, fo, &how);
    {   static const char *mc; static int mc_init;      /* 2026-12-27 (E091 store gap): SPLAT_MISS_CODE=<dir>: the code of a stage made at the draw, to find its source file */
        if (!mc_init) { mc = getenv("SPLAT_MISS_CODE"); mc_init = 1; if (mc) CreateDirectoryA(mc, NULL); }
        if (mc && how && v && src.code && src.code_len > 0) {
            char fn[300]; snprintf(fn, sizeof fn, "%s/%d_%016llx.bin", mc, s, (unsigned long long)v->hb);
            FILE *mf = GetFileAttributesA(fn) == INVALID_FILE_ATTRIBUTES ? fopen(fn, "wb") : NULL;
            if (mf) { fwrite(src.code, 1, (size_t)src.code_len, mf); fclose(mf); }
            snprintf(fn, sizeof fn, "%s/%d_%016llx.cd", mc, s, (unsigned long long)v->hb);
            if (src.cdata && src.cdata_size && GetFileAttributesA(fn) == INVALID_FILE_ATTRIBUTES && (mf = fopen(fn, "wb"))) { fwrite(src.cdata, 1, src.cdata_size, mf); fclose(mf); }
        } }
    if (how) { LONG64 dt = tk() - t0; hold_note(how == 1 ? H_STAGE_DRAW : H_STAGE_WAIT, dt); g_tm[6] += dt;
        if (holdlog_on()) { LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
            printf("nvn_vk_hold: frame %lld (%s): %s STAGE %s, %.2f ms: program #%d, code %016llx, key asked %x %x %x %x (kept %x %x %x %x), forced outputs %x; %s\n", (long long)nvn_front_frame_next(), g_in_fight ? "fight" : "no fight",
                   s == 5 ? "compute" : s ? "fragment" : "vertex", how == 1 ? "made at the draw" : "waited for (a worker was making it)", (double)dt * 1000.0 / (double)fq.QuadPart, p->serial, (unsigned long long)v->hb,
                   key[0], key[1], key[2], key[3], v->key[0], v->key[1], v->key[2], v->key[3], fo, v->from_rec ? "from its record on disk" : "translated now (no record)");
            EnterCriticalSection(&g_sh_lock);
            printf("nvn_vk_hold:     %s; jobs waiting now: %lld foreground, %lld background (container scan)\n", ho_text(v->hb), (long long)(g_jq_queued - g_jq_done), (long long)(g_bq_queued - g_bq_done));
            LeaveCriticalSection(&g_sh_lock); } }
    st->vk = v; memcpy(v->local, st->local, sizeof v->local);
    return v->ok ? v : NULL;
}

/* ---------------------------------------------------------------- pipelines */
typedef struct { uint32_t vs, fs, chanmask, sample_mask; int32_t cfmt[8], dfmt; uint8_t topo_class, ncolor, samples, poly, a2c, dclamp, logic, sshade, blend_on, pad[3]; uint8_t blend[8][8]; PKEY_VI } PKey;
typedef struct Pipe { PKey k; VkPipeline p, p_fast; /* p_fast: the pipeline linked at once, after the optimised one took its place */ VkPipelineLayout layout; VkDescriptorSetLayout dl[2]; int nb[2], push0; VStage *vs, *fs; volatile LONG state; uint8_t recorded, predicted, used, libbed, lib_how, hot; struct Pipe *next; uint64_t h; } Pipe;      /* libbed: linked from libraries (layout and set layouts belong to the pair library); lib_how: 0 the pair library was there, 1 compiled by this build, 2 waited for */      /* state: 0 queued for a worker, 1 being made, 2 made */
/* 2026-12-16 (render-thread profile, A07: pipe_find's memcmp 3.6 % + hash 1.8 %): 1,024 buckets held ~10,700 pipelines
 * (chains of ~10 compared with memcmp per draw). Now 65,536 buckets, and the stored hash is compared before the key. */
#define PIPE_BUCKETS (1u << 16)
static Pipe *g_pipes[PIPE_BUCKETS];
static void pkey_targets(PKey *k);
static int pkey_targets_of(PKey *k, int ncol, const TargetRef *col, const TargetRef *depth);
static VkBlendFactor blend_factor(unsigned f) {
    static const uint8_t m[9] = {VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
                                 VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_SRC_ALPHA_SATURATE};
    if (f >= 3 && f <= 0xB) return (VkBlendFactor)m[f - 3];
    switch (f) { case 1: return VK_BLEND_FACTOR_ZERO; case 2: return VK_BLEND_FACTOR_ONE; case 0x10: return VK_BLEND_FACTOR_SRC1_COLOR; case 0x11: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR; case 0x12: return VK_BLEND_FACTOR_SRC1_ALPHA;
                 case 0x13: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA; case 0x61: return VK_BLEND_FACTOR_CONSTANT_COLOR; case 0x62: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR; case 0x63: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
                 case 0x64: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA; }
    return VK_BLEND_FACTOR_ONE;
}
static VkBlendOp blend_op(unsigned e) { static const uint8_t m[6] = {VK_BLEND_OP_ADD, VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_REVERSE_SUBTRACT, VK_BLEND_OP_MIN, VK_BLEND_OP_MAX}; return (VkBlendOp)m[e < 6 ? e : 1]; }
static void layout_bindings(VStage *v, int s, VkDescriptorSetLayoutBinding *b0, int *n0, VkDescriptorSetLayoutBinding *b1, int *n1) {
    VkFlags sf = s ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
    for (unsigned n = 1; n < 18; n++) if (v->cbufs >> n & 1) { VkDescriptorSetLayoutBinding b = {40u * (unsigned)s + n, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, sf, NULL}; b0[(*n0)++] = b; }
    for (unsigned k = 0; k < 16; k++) if (v->ssbos >> k & 1) { VkDescriptorSetLayoutBinding b = {40u * (unsigned)s + 20 + k, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, sf, NULL}; b0[(*n0)++] = b; }
    for (int i = 0; i < v->nsmp; i++) { VkDescriptorSetLayoutBinding b = {v->smp[i].binding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, sf, NULL}; b1[(*n1)++] = b; }
}
static Pipe *pipe_find(const PKey *k, uint64_t h) { for (Pipe *p = g_pipes[h & (PIPE_BUCKETS - 1)]; p; p = p->next) if (p->h == h && !memcmp(&p->k, k, sizeof *k)) return p; return NULL; }      /* g_sh_lock held */
static Pipe *pipe_new(const PKey *k, VStage *vs, VStage *fs, uint64_t h, int state) {                                                                                 /* g_sh_lock held */
    Pipe *p = calloc(1, sizeof *p);
    p->k = *k; p->vs = vs; p->fs = fs; p->state = state; p->h = h;
    p->next = g_pipes[h & (PIPE_BUCKETS - 1)]; g_pipes[h & (PIPE_BUCKETS - 1)] = p;
    return p;
}
/* ---- Session 9: graphics pipeline libraries (VK_EXT_graphics_pipeline_library; D.has_gpl, SSBU_VK_GPL=1).
 * What a first run did not know at loading is (a) the pass formats a stage pair will be drawn with and (b) the topology
 * class: everything else of the key is dynamic state since session 4. With libraries the expensive part, the two shader
 * stages, is compiled WITHOUT those: one "pair library" per (vertex stage, fragment stage, samples, sample shading) holds
 * the pre-rasterization and the fragment shader state; it is made by the workers when the game hands the program over
 * (job_prog). The formats live in a "fragment output" library per pass signature and the topology class in a "vertex input"
 * library (three of them): both hold no shader and are made in microseconds. A draw LINKS the three (no compilation).
 * Not covered: a pair nobody announced (a fragment stage bound with the vertex stage of another program): its pair
 * library is compiled at the draw as the whole pipeline was before (counted: "pair library compiled at a draw"). */
typedef struct PairLib { VStage *vs, *fs; uint8_t samples, sshade; volatile LONG state; VkPipeline lib; VkPipelineLayout layout; VkDescriptorSetLayout dl[2]; int nb[2], push0; struct PairLib *next; } PairLib;
static PairLib *g_plib[1024];
static CRITICAL_SECTION g_gpl_lock;
static volatile LONG g_in_fight;
/* Session 13: PIPELINE CREATION FEEDBACK (core in Vulkan 1.3): the driver's own answer to "was this compiled now or taken
 * from the pipeline cache". Chained to every stage library and every link. [0] stage libraries, [1] links; hit = the
 * driver set APPLICATION_PIPELINE_CACHE_HIT, miss = valid feedback without it, none = the driver gave no valid feedback.
 * The same split for creations on the render thread in a fight frame ("f"), with the time of the misses. Line
 * "nvn_vk_feedback:" at exit; with SSBU_VK_HOLDLOG=1 one line "nvn_vk_first:" per creation at a draw in a fight frame. */
typedef struct { uint32_t flags; uint64_t duration; } FbRec;
typedef struct { VkStructureType sType; const void *pNext; FbRec *pPipelineCreationFeedback; uint32_t pipelineStageCreationFeedbackCount; FbRec *pPipelineStageCreationFeedbacks; } FbInfo;
static volatile LONG64 g_pc_dirty, g_pc_dirty_saved;      /* session 14: creations the driver's cache did not answer (stage libraries by feedback; whole pipelines by their time, over 3 ms), and the count at the last read-out */
static void pc_dirty_time(LONG64 t0) { LARGE_INTEGER fq; QueryPerformanceFrequency(&fq); if ((tk() - t0) * 1000 > 3 * fq.QuadPart) InterlockedIncrement64(&g_pc_dirty); }
static LONG64 g_fb_hit[2], g_fb_miss[2], g_fb_none[2], g_fb_fhit[2], g_fb_fmiss[2], g_fb_fmiss_tk[2], g_fb_fhit_tk[2], g_fb_miss_ns[2];
static DWORD g_render_tid;
static void fb_note(int kind, const FbRec *f, LONG64 ticks) {
    int valid = f->flags & 1, hit = valid && (f->flags & 2);
    InterlockedIncrement64(!valid ? &g_fb_none[kind] : hit ? &g_fb_hit[kind] : &g_fb_miss[kind]);
    if (kind == 0 && !hit) InterlockedIncrement64(&g_pc_dirty);      /* session 14: a stage library the pipeline cache did not have: the file on disk is now older than the cache */
    if (valid && !hit) InterlockedAdd64(&g_fb_miss_ns[kind], (LONG64)f->duration);
    if (rt_side() && g_in_fight) {
        static int nl;
        LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
        if (hit) { g_fb_fhit[kind]++; g_fb_fhit_tk[kind] += ticks; } else { g_fb_fmiss[kind]++; g_fb_fmiss_tk[kind] += ticks; }
        if (holdlog_on() && nl++ < 2000) printf("nvn_vk_first: frame %lld (fight): %s at a draw: %s, %.3f ms (the driver's own time %.3f ms)\n", (long long)nvn_front_frame_next(), kind ? "pipeline LINKED" : "stage LIBRARY made",
                                                !valid ? "no feedback from the driver" : hit ? "pipeline cache HIT" : "COMPILED NOW (not in the pipeline cache)", (double)ticks * 1000.0 / (double)fq.QuadPart, (double)f->duration / 1e6);
    }
}
static struct { PKey k; VkPipeline lib; } g_olib[128];
static int g_nolib;
static VkPipeline g_vilib[3];
static LONG64 g_gpl_made, g_gpl_made_tk, g_gpl_draw, g_gpl_draw_tk, g_gpl_draw_max, g_gpl_wait, g_gpl_wait_tk, g_gpl_link, g_gpl_link_tk, g_gpl_link_max, g_gpl_dlink, g_gpl_dlink_tk, g_gpl_dlink_max, g_gpl_dlink_fight;
static DWORD g_render_tid;
static uint32_t pipe_dyn_list(VkDynamicState *dyn) {
    static const VkDynamicState base[20] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_LINE_WIDTH, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
        VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE,
        VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE, VK_DYNAMIC_STATE_VERTEX_INPUT_EXT};
    uint32_t ndyn = 20;
    memcpy(dyn, base, sizeof base);
    if (D.has_eds3) {
        dyn[ndyn++] = VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT; dyn[ndyn++] = VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT; dyn[ndyn++] = VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT; dyn[ndyn++] = VK_DYNAMIC_STATE_POLYGON_MODE_EXT;
        dyn[ndyn++] = VK_DYNAMIC_STATE_ALPHA_TO_COVERAGE_ENABLE_EXT; dyn[ndyn++] = VK_DYNAMIC_STATE_SAMPLE_MASK_EXT;
        if (D.f2.features.depthClamp) dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT;
    }
    return ndyn;
}
static void gpl_ms(VkPipelineMultisampleStateCreateInfo *ms, VkSampleMask *smask, int samples, int sshade) {      /* the same in the pair library and in the fragment output library */
    memset(ms, 0, sizeof *ms);
    ms->sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    *smask = 0xffffffffu;
    ms->rasterizationSamples = (VkSampleCountFlagBits)(samples ? samples : 1); ms->pSampleMask = smask;
    if (sshade == 1 && D.f2.features.sampleRateShading) { ms->sampleShadingEnable = VK_TRUE; ms->minSampleShading = 1.0f; }
}
/* Any thread, no lock held: the pair library; *how: 0 it was there, 1 compiled by this call, 2 waited for the thread compiling it. */
static PairLib *pairlib_ensure(VStage *vs, VStage *fs, int samples, int sshade, int *how) {
    unsigned h = (vs->id * 2654435761u ^ (fs ? fs->id * 40503u : 0) ^ (unsigned)(samples * 131 + sshade)) & 1023;
    PairLib *l;
    int mine = 0;
    LONG64 t0 = tk();
    *how = 0;
    EnterCriticalSection(&g_sh_lock);
    for (l = g_plib[h]; l; l = l->next) if (l->vs == vs && l->fs == fs && l->samples == samples && l->sshade == sshade) break;
    if (!l) { l = calloc(1, sizeof *l); l->vs = vs; l->fs = fs; l->samples = (uint8_t)samples; l->sshade = (uint8_t)sshade; l->state = 1; l->next = g_plib[h]; g_plib[h] = l; mine = 1; }
    else if (l->state == 1) { *how = 2; while (l->state < 2) WD_SLEEP(&g_sh_cv, &g_sh_lock, INFINITE); }
    LeaveCriticalSection(&g_sh_lock);
    if (!mine) { if (*how == 2) { InterlockedIncrement64(&g_gpl_wait); InterlockedAdd64(&g_gpl_wait_tk, tk() - t0); } return l; }
    *how = 1;
    VkDescriptorSetLayoutBinding b0[80], b1[140];
    layout_bindings(vs, 0, b0, &l->nb[0], b1, &l->nb[1]);
    if (fs) layout_bindings(fs, 1, b0, &l->nb[0], b1, &l->nb[1]);
    for (int i = 0; i < 2; i++) {
        VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = (uint32_t)l->nb[i]; li.pBindings = i ? b1 : b0;
        if (i == 0 && D.has_push && l->nb[0] <= 32) { li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR; l->push0 = 1; }
        VKC(vkCreateDescriptorSetLayout(V.device, &li, NULL, &l->dl[i]));
    }
    VkPushConstantRange pc = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
    VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 2; pl.pSetLayouts = l->dl; pl.pushConstantRangeCount = 1; pl.pPushConstantRanges = &pc;
    VKC(vkCreatePipelineLayout(V.device, &pl, NULL, &l->layout));
    VkPipelineShaderStageCreateInfo st[2];
    memset(st, 0, sizeof st);
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vs->mod; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fs ? fs->mod : NULL; st[1].pName = "main";
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1; vp.scissorCount = 1;
    VkPipelineRasterizationProvokingVertexStateCreateInfoEXT pv = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT};
    pv.provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.lineWidth = 1.0f;
    if (D.has_pv) rs.pNext = &pv;
    VkPipelineMultisampleStateCreateInfo ms; VkSampleMask smask;
    gpl_ms(&ms, &smask, samples, sshade);
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    ds.maxDepthBounds = 1.0f;
    VkDynamicState dyn[32];
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = pipe_dyn_list(dyn); dy.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    VkGraphicsPipelineLibraryCreateInfoEXT gl = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
    gl.pNext = &ri; gl.flags = VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT | VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT;
    VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gi.pNext = &gl; gi.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT; gi.stageCount = fs ? 2 : 1; gi.pStages = st; gi.pViewportState = &vp; gi.pRasterizationState = &rs; gi.pMultisampleState = &ms;
    gi.pDepthStencilState = &ds; gi.pDynamicState = &dy; gi.layout = l->layout;
    VkResult r = pw_graphics(g_pcache, &gi, &l->lib);
    if (r != VK_SUCCESS) vkd_fail("vkCreateGraphicsPipelines, pair library (vertex stage %u, fragment stage %u): %s", vs->id, fs ? fs->id : 0, vk_result_name(r));
    LONG64 dt = tk() - t0;
    EnterCriticalSection(&g_sh_lock);
    l->state = 2;
    WakeAllConditionVariable(&g_sh_cv);
    LeaveCriticalSection(&g_sh_lock);
    if (rt_side()) {    /* compiled at a draw: the hold the libraries are there to remove */
        g_gpl_draw++; g_gpl_draw_tk += dt; if (dt > g_gpl_draw_max) g_gpl_draw_max = dt;
        if (holdlog_on()) { LARGE_INTEGER fq; QueryPerformanceFrequency(&fq); printf("nvn_vk_hold: frame %lld (%s): PAIR LIBRARY compiled at the draw, %.2f ms: vertex code %016llx (forced outputs %x), fragment code %016llx (%s)\n", (long long)nvn_front_frame_next(), g_in_fight ? "fight" : "no fight",
                                   (double)dt * 1000.0 / (double)fq.QuadPart, (unsigned long long)vs->hb, vs->fo, (unsigned long long)(fs ? fs->hb : 0), fs && fs->fragonly ? "a fragment stage of a program without a vertex stage" : "a program with both stages, or a pair the look-ahead met"); }
    } else { InterlockedIncrement64(&g_gpl_made); InterlockedAdd64(&g_gpl_made_tk, dt); }
    return l;
}
static VkPipeline gpl_vilib(int topo_class) {
    EnterCriticalSection(&g_gpl_lock);
    if (!g_vilib[topo_class]) {
        VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = topo_class == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : topo_class == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkDynamicState dyn[32];
        VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dy.dynamicStateCount = pipe_dyn_list(dyn); dy.pDynamicStates = dyn;
        VkGraphicsPipelineLibraryCreateInfoEXT gl = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
        gl.flags = VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT;
        VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gi.pNext = &gl; gi.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT; gi.pInputAssemblyState = &ia; gi.pDynamicState = &dy;
        VKC(pw_graphics(NULL, &gi, &g_vilib[topo_class]));
    }
    VkPipeline p = g_vilib[topo_class];
    LeaveCriticalSection(&g_gpl_lock);
    return p;
}
static VkPipeline gpl_olib(const PKey *k0) {
    PKey k = *k0;
    k.vs = k.fs = 0; k.topo_class = 0;
    EnterCriticalSection(&g_gpl_lock);
    int i;
    for (i = 0; i < g_nolib; i++) if (!memcmp(&g_olib[i].k, &k, sizeof k)) break;
    if (i == g_nolib) {
        if (g_nolib == 128) vkd_fail("more than 128 pass signatures (fragment output libraries)");
        VkPipelineMultisampleStateCreateInfo ms; VkSampleMask smask;
        gpl_ms(&ms, &smask, k.samples, k.sshade);
        VkPipelineColorBlendAttachmentState ba[8];
        memset(ba, 0, sizeof ba);
        for (int c = 0; c < k.ncolor; c++) { ba[c].colorWriteMask = 15; ba[c].srcColorBlendFactor = ba[c].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE; ba[c].dstColorBlendFactor = ba[c].dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE; }      /* dynamic (extended dynamic state 3) */
        VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = k.ncolor; cb.pAttachments = ba;
        if (k.logic != 3 && D.f2.features.logicOp) { cb.logicOpEnable = VK_TRUE; cb.logicOp = (VkLogicOp)(k.logic & 15); }
        VkDynamicState dyn[32];
        VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dy.dynamicStateCount = pipe_dyn_list(dyn); dy.pDynamicStates = dyn;
        VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        VkFormat cf[8];
        for (int c = 0; c < 8; c++) cf[c] = (VkFormat)k.cfmt[c];
        ri.colorAttachmentCount = k.ncolor; ri.pColorAttachmentFormats = cf;
        if (fmt_aspect((VkFormat)k.dfmt) & VK_IMAGE_ASPECT_DEPTH_BIT) ri.depthAttachmentFormat = (VkFormat)k.dfmt;
        if (k.dfmt && (fmt_aspect((VkFormat)k.dfmt) & VK_IMAGE_ASPECT_STENCIL_BIT)) ri.stencilAttachmentFormat = (VkFormat)k.dfmt;
        VkGraphicsPipelineLibraryCreateInfoEXT gl = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
        gl.pNext = &ri; gl.flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;
        VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gi.pNext = &gl; gi.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT; gi.pMultisampleState = &ms; gi.pColorBlendState = &cb; gi.pDynamicState = &dy;
        VKC(pw_graphics(NULL, &gi, &g_olib[i].lib));
        g_olib[i].k = k; g_nolib++;
    }
    VkPipeline p = g_olib[i].lib;
    LeaveCriticalSection(&g_gpl_lock);
    return p;
}
/* ---- SSBU_VK_GPL=2: one library per STAGE instead of per pair, so that no pair has to be known before its draw (a fragment
 * stage of a program without a vertex stage is drawn with the vertex stage of another program: 24 of the 30 libraries still
 * compiled at a draw in run s9gn2). Two libraries of one pipeline must agree on every descriptor set layout both use, and our
 * sets hold the bindings of both stages; so every stage library is made with ONE layout that declares every binding a vertex
 * or a fragment stage can have (set 0: 66 buffers, set 1: 128 samplers; a declared binding a shader does not use needs no
 * descriptor). The price: set 0 is too large for push descriptors (32), so a draw allocates and writes a set instead.
 * A draw links: vertex input + vertex stage library + fragment stage library + fragment output. A vertex stage drawn with no
 * fragment stage has a second library holding the (empty) fragment shader state as well. Sample shading (never met:
 * 0 of 1,380 recorded keys) takes the pair library path. */
static VkDescriptorSetLayout g_udl[2];
static VkPipelineLayout g_ulayout;
static int gpl_sep(void) { static int m = -1; if (m < 0) m = D.has_gpl && vk_gpl_mode() >= 2; return m; }
static void gpl_universal(void) {
    EnterCriticalSection(&g_gpl_lock);
    if (!g_ulayout) {
        static VkDescriptorSetLayoutBinding b0[66], b1[128];
        int n0 = 0, n1 = 0;
        for (unsigned s = 0; s < 2; s++) {
            VkFlags sf = s ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
            for (unsigned n = 1; n < 18; n++) { VkDescriptorSetLayoutBinding b = {40u * s + n, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, sf, NULL}; b0[n0++] = b; }
            for (unsigned k = 0; k < 16; k++) { VkDescriptorSetLayoutBinding b = {40u * s + 20 + k, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, sf, NULL}; b0[n0++] = b; }
            for (unsigned u = 0; u < 32; u++) { VkDescriptorSetLayoutBinding b = {40u * s + u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, sf, NULL}; b1[n1++] = b; b.binding += 240; b1[n1++] = b; }
        }
        for (int i = 0; i < 2; i++) {
            VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            li.bindingCount = (uint32_t)(i ? n1 : n0); li.pBindings = i ? b1 : b0;
            VKC(vkCreateDescriptorSetLayout(V.device, &li, NULL, &g_udl[i]));
        }
        VkPushConstantRange pc = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
        VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 2; pl.pSetLayouts = g_udl; pl.pushConstantRangeCount = 1; pl.pPushConstantRanges = &pc;
        VKC(vkCreatePipelineLayout(V.device, &pl, NULL, &g_ulayout));
    }
    LeaveCriticalSection(&g_gpl_lock);
}
static int gpl_opt_on(void);
static int stage_fits_universal(const VStage *v) { for (int i = 0; i < v->nsmp; i++) { unsigned b = v->smp[i].binding; if (b >= 240) b -= 240; if (b >= 80 || b % 40u >= 32) return 0; } return 1; }      /* texture units 0..31 only */
static void area_draw_wait(void);                 /* Splat2nRecomp 2026-12-07 (below, with the area mode) */
static int pbin_load_on(void); static VkResult pb_make(VStage *v, int isfs, VkGraphicsPipelineCreateInfo *gi, VkPipeline *lib);      /* SPLAT_PBIN_LOAD test (below) */
/* Any thread, no lock held: the library of one stage (alone: a vertex stage that is drawn without a fragment stage). */
static VkPipeline stagelib_ensure(VStage *v, int alone, int *how) {
    VkPipeline *lib = alone ? &v->lib2 : &v->lib;
    volatile LONG *state = alone ? &v->lib2_state : &v->lib_state;
    int mine = 0;
    if (*state == 0 && rt_side()) area_draw_wait();      /* a draw would compile it now: first let a newly loaded area's work end (it may be among it: then a cache hit) */
    LONG64 t0 = tk();
    *how = 0;
    gpl_universal();
    EnterCriticalSection(&g_sh_lock);
    if (*state == 0) { *state = 1; mine = 1; }
    else if (*state == 1) { *how = 2; workers_boost(); while (*state < 2) WD_SLEEP(&g_sh_cv, &g_sh_lock, INFINITE); }
    LeaveCriticalSection(&g_sh_lock);
    if (!mine) { if (*how == 2) { InterlockedIncrement64(&g_gpl_wait); InterlockedAdd64(&g_gpl_wait_tk, tk() - t0); } return *lib; }
    *how = 1;
    int isfs = v->stage == 1;
    VkPipelineShaderStageCreateInfo st = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    st.stage = isfs ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT; st.module = v->mod; st.pName = "main";
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1; vp.scissorCount = 1;
    VkPipelineRasterizationProvokingVertexStateCreateInfoEXT pv = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT};
    pv.provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.lineWidth = 1.0f;
    if (D.has_pv) rs.pNext = &pv;
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    ds.maxDepthBounds = 1.0f;
    VkDynamicState dyn[32];
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = pipe_dyn_list(dyn); dy.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    VkGraphicsPipelineLibraryCreateInfoEXT gl = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
    gl.pNext = &ri; gl.flags = isfs ? VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT : VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT | (alone ? VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT : 0);
    VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    /* session 10: the link-time-optimisation information is kept only when something will ask for it (SSBU_VK_GPL_OPT=1) */
    gi.pNext = &gl; gi.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | (gpl_opt_on() ? VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT : 0); gi.stageCount = 1; gi.pStages = &st; gi.pDynamicState = &dy; gi.layout = g_ulayout;
    if (!isfs) { gi.pViewportState = &vp; gi.pRasterizationState = &rs; }
    if (isfs || alone) gi.pDepthStencilState = &ds;
    FbRec fb_all = {0, 0}, fb_st = {0, 0};
    FbInfo fbi = {(VkStructureType)1000192000, NULL, &fb_all, 1, &fb_st};
    ri.pNext = &fbi;
    static int slog = -1; if (slog < 0) slog = getenv("SPLAT_STAGELOG") != NULL;      /* Splat2nRecomp: a start without a "done" = the stage the driver hangs on */
    if (slog) { printf("splat_stagelib: start %s spv %016llx%s\n", isfs ? "fragment" : "vertex", (unsigned long long)v->spvh, alone ? " alone" : ""); fflush(stdout); }
    VkResult r = (!alone && pbin_load_on() && pb_make(v, isfs, &gi, lib) == VK_SUCCESS) ? VK_SUCCESS : pw_graphics(g_pcache, &gi, lib);      /* SPLAT_PBIN_LOAD test */
    if (slog) { printf("splat_stagelib: done spv %016llx (%.0f ms)\n", (unsigned long long)v->spvh, (double)(tk() - t0) * 1000.0 / (double)({ LARGE_INTEGER f_; QueryPerformanceFrequency(&f_); f_.QuadPart; })); }
    /* (2026-10-21, tester: AMD RX 6750 XT, VK_ERROR_INITIALIZATION_FAILED during the first-run preparation) tried again, then
     * without the pipeline cache; if the driver still refuses, the next start uses whole pipelines (no stage libraries):
     * the marker file ../cache/vk/no_stage_libraries.txt (vk_gpl_mode), deleted by hand to try the libraries again */
    for (int t = 0; r != VK_SUCCESS && t < 3; t++) {
        printf("nvn_vk: the driver refused the stage library (%s stage %u): %s; trying again%s\n", isfs ? "fragment" : "vertex", v->id, vk_result_name(r), t == 2 ? " without the pipeline cache" : "");
        fflush(stdout);
        Sleep(50 << t);
        r = pw_graphics(t == 2 ? VK_NULL_HANDLE : g_pcache, &gi, lib);
    }
    if (r != VK_SUCCESS) {
        FILE *mk = fopen("cache/vk/no_stage_libraries.txt", "w");
        if (mk) { fprintf(mk, "The graphics driver refused a stage library (%s): the game uses whole pipelines from the next start. Delete this file to try the libraries again.\n", vk_result_name(r)); fclose(mk); }
        vkd_fail("vkCreateGraphicsPipelines, stage library (%s stage %u): %s. START THE GAME AGAIN: from now on it uses whole pipelines, which this driver accepts", isfs ? "fragment" : "vertex", v->id, vk_result_name(r));
    }
    LONG64 dt = tk() - t0;
    fb_note(0, &fb_all, dt);
    if ((fb_all.flags & 1) && !(fb_all.flags & 2)) {      /* 2026-11-27: every stage the driver compiles (not in its cache), to compare runs */
        {   /* 2026-12-22: logs/play/stagemiss.txt, EVERY such stage (stdout keeps only 200): the scene, frame, fight and
             * thread of each, for tools/77 (which shaders the shader builder missed, and why) */
            static FILE *mf; static LONG mf_tried; static SRWLOCK mf_lock = SRWLOCK_INIT;
            AcquireSRWLockExclusive(&mf_lock);
            if (!mf && !InterlockedExchange(&mf_tried, 1)) { { char mp[300]; extern const char *rt_log_dir(void); snprintf(mp, sizeof mp, "%s/stagemiss.txt", rt_log_dir()); mf = fopen(mp, "w"); }      /* 2026-12-23: the run's own log folder (the shader builder's compiles had overwritten the game's file) */ if (mf) fprintf(mf, "# frame scene fight render_thread stage spv alone ms hb key0 key1 key2 key3 fo dep in_attr from_rec\n"); }
            if (mf) { fprintf(mf, "%lld %s %d %d %s %016llx %d %.0f %016llx %08x %08x %08x %08x %x %x %x %d\n", (long long)g_rframe, g_dip_area ? g_dip_area : "?", g_in_fight ? 1 : 0, rt_side() ? 1 : 0, isfs ? "fragment" : "vertex", (unsigned long long)v->spvh, alone, (double)fb_all.duration / 1e6, (unsigned long long)v->hb, v->key[0], v->key[1], v->key[2], v->key[3], v->fo, v->dep, v->in_attr, v->from_rec); fflush(mf); }
            ReleaseSRWLockExclusive(&mf_lock);
        }
        static LONG nmiss; if (InterlockedIncrement(&nmiss) <= 200) printf("splat_stagemiss: %s spv %016llx%s compiled by the driver in %.0f ms (hb %016llx key %08x %08x %08x %08x fo %x dep %x in_attr %x from_rec %d)\n", isfs ? "fragment" : "vertex", (unsigned long long)v->spvh, alone ? " alone" : "", (double)fb_all.duration / 1e6, (unsigned long long)v->hb, v->key[0], v->key[1], v->key[2], v->key[3], v->fo, v->dep, v->in_attr, v->from_rec);
    }
    EnterCriticalSection(&g_sh_lock);
    *state = 2;
    WakeAllConditionVariable(&g_sh_cv);
    LeaveCriticalSection(&g_sh_lock);
    if (rt_side()) {
        g_gpl_draw++; g_gpl_draw_tk += dt; if (dt > g_gpl_draw_max) g_gpl_draw_max = dt;
        if (holdlog_on()) { LARGE_INTEGER fq; QueryPerformanceFrequency(&fq); printf("nvn_vk_hold: frame %lld (%s): STAGE LIBRARY compiled at the draw, %.2f ms: %s code %016llx (key %x %x %x %x, forced outputs %x)%s\n", (long long)nvn_front_frame_next(), g_in_fight ? "fight" : "no fight",
                                   (double)dt * 1000.0 / (double)fq.QuadPart, isfs ? "fragment" : "vertex", (unsigned long long)v->hb, v->key[0], v->key[1], v->key[2], v->key[3], v->fo, alone ? " (a vertex stage drawn without a fragment stage)" : ""); }
    } else { InterlockedIncrement64(&g_gpl_made); InterlockedAdd64(&g_gpl_made_tk, dt); }
    return *lib;
}
/* 2026-12-22 TEST (SPLAT_PBIN_BENCH=<n>, at render frame SPLAT_PBIN_BENCH_AT, default 900): would VK_KHR_pipeline_binary
 * make the start faster? n stage libraries already made this run are made again, timed, three ways: (a) from the pipeline
 * cache (today's path: every start makes ~13.6k of them, all cache hits), (b) with no cache (only the driver's own disk
 * cache), (c) from a pipeline binary captured from them just before. One line of averages; nothing is kept or changed. */
/* Two-run version (fair: a second creation in the same process costs the driver nothing): SPLAT_PBIN_SAVE=1 writes, at the
 * bench frame, the binary of every stage library made so far to cache/vk/pbin_test.bin; a later start with SPLAT_PBIN_LOAD=1
 * makes each stage library it finds there from its binary (no pipeline cache) instead of from the cache; the prewarm
 * profile (SSBU_VK_PREWARM_PROFILE=1) then shows the stage libraries' API time of both starts. TEST ONLY. */
typedef struct PbEnt { uint64_t spvh; int isfs; VkPipelineBinaryKeyKHR key; uint8_t *data; size_t size; struct PbEnt *next; } PbEnt;
static PbEnt *g_pb[8192]; static volatile LONG g_pb_state; static LONG64 g_pb_used, g_pb_fail;
static int pbin_load_on(void) { static int on = -1; if (on < 0) on = getenv("SPLAT_PBIN_LOAD") && atoi(getenv("SPLAT_PBIN_LOAD")) && D.has_pbin; return on; }
static void pb_load(void) {
    if (InterlockedCompareExchange(&g_pb_state, 1, 0) != 0) { while (g_pb_state != 2) Sleep(1); return; }
    FILE *f = fopen("cache/vk/pbin_test.bin", "rb"); int n = 0; size_t bytes = 0;
    while (f) {
        PbEnt e; uint32_t ks; memset(&e, 0, sizeof e);
        if (fread(&e.spvh, 8, 1, f) != 1 || fread(&e.isfs, 4, 1, f) != 1 || fread(&ks, 4, 1, f) != 1 || ks > VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR || fread(e.key.key, 1, ks, f) != ks || fread(&e.size, 8, 1, f) != 1 || !e.size || e.size > (64u << 20)) break;
        e.key.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR; e.key.keySize = ks;
        PbEnt *p = malloc(sizeof *p); *p = e; p->data = malloc(e.size);
        if (!p->data || fread(p->data, 1, e.size, f) != e.size) { free(p->data); free(p); break; }
        unsigned h = (unsigned)(e.spvh ^ (e.spvh >> 29) ^ (uint64_t)e.isfs) & 8191; p->next = g_pb[h]; g_pb[h] = p; n++; bytes += e.size;
    }
    if (f) fclose(f);
    printf("splat_pbin: %d stage binaries read from cache/vk/pbin_test.bin (%.1f MB)\n", n, bytes / 1048576.0); fflush(stdout);
    g_pb_state = 2;
}
static PbEnt *pb_find(uint64_t spvh, int isfs) {
    if (g_pb_state != 2) pb_load();
    for (PbEnt *p = g_pb[(unsigned)(spvh ^ (spvh >> 29) ^ (uint64_t)isfs) & 8191]; p; p = p->next) if (p->spvh == spvh && p->isfs == isfs) return p;
    return NULL;
}
/* stagelib_ensure, SPLAT_PBIN_LOAD: the library from its binary; VK_SUCCESS or the caller makes it the usual way */
static VkResult pb_make(VStage *v, int isfs, VkGraphicsPipelineCreateInfo *gi, VkPipeline *lib) {
    PbEnt *e = pb_find(v->spvh, isfs);
    if (!e) return VK_ERROR_UNKNOWN;
    static PFN_vkCreatePipelineBinariesKHR cpb; static PFN_vkDestroyPipelineBinaryKHR dpb;
    if (!cpb) { dpb = (PFN_vkDestroyPipelineBinaryKHR)vkGetDeviceProcAddr(V.device, "vkDestroyPipelineBinaryKHR"); cpb = (PFN_vkCreatePipelineBinariesKHR)vkGetDeviceProcAddr(V.device, "vkCreatePipelineBinariesKHR"); }
    VkPipelineBinaryDataKHR bd = {e->size, e->data}; VkPipelineBinaryKeysAndDataKHR kd = {1, &e->key, &bd};
    VkPipelineBinaryCreateInfoKHR ci = {VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR}; ci.pKeysAndDataInfo = &kd;
    VkPipelineBinaryKHR hb = NULL; VkPipelineBinaryHandlesInfoKHR hi = {VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR}; hi.pipelineBinaryCount = 1; hi.pPipelineBinaries = &hb;
    if (cpb(V.device, &ci, NULL, &hi) != VK_SUCCESS) { InterlockedIncrement64(&g_pb_fail); return VK_ERROR_UNKNOWN; }
    VkPipelineBinaryInfoKHR bi = {VK_STRUCTURE_TYPE_PIPELINE_BINARY_INFO_KHR}; bi.binaryCount = 1; bi.pPipelineBinaries = &hb; bi.pNext = gi->pNext;
    const void *was = gi->pNext; gi->pNext = &bi;
    VkResult r = pw_graphics(VK_NULL_HANDLE, gi, lib);
    gi->pNext = was; dpb(V.device, hb, NULL);
    if (r == VK_SUCCESS) InterlockedIncrement64(&g_pb_used); else { InterlockedIncrement64(&g_pb_fail); *lib = NULL; }
    return r;
}
static void pbin_save_all(void) {
    PFN_vkCreatePipelineBinariesKHR cpb = (PFN_vkCreatePipelineBinariesKHR)vkGetDeviceProcAddr(V.device, "vkCreatePipelineBinariesKHR");
    PFN_vkGetPipelineBinaryDataKHR gpd = (PFN_vkGetPipelineBinaryDataKHR)vkGetDeviceProcAddr(V.device, "vkGetPipelineBinaryDataKHR");
    PFN_vkDestroyPipelineBinaryKHR dpb = (PFN_vkDestroyPipelineBinaryKHR)vkGetDeviceProcAddr(V.device, "vkDestroyPipelineBinaryKHR");
    PFN_vkReleaseCapturedPipelineDataKHR rcd = (PFN_vkReleaseCapturedPipelineDataKHR)vkGetDeviceProcAddr(V.device, "vkReleaseCapturedPipelineDataKHR");
    FILE *f = fopen("cache/vk/pbin_test.bin", "wb"); if (!f) return;
    int n = 0, fail = 0; size_t bytes = 0; LONG64 t0 = tk(); LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    for (int i = 0; i < 4096; i++) for (VStage *v = g_vstage[i]; v; v = v->next) {
        if (!v->lib || v->lib_state != 2 || !v->mod || (v->stage != 0 && v->stage != 1)) continue;
        int isfs = v->stage == 1;
        /* the same create info as stagelib_ensure (alone = 0) */
        VkPipelineShaderStageCreateInfo st = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        st.stage = isfs ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT; st.module = v->mod; st.pName = "main";
        VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO}; vp.viewportCount = 1; vp.scissorCount = 1;
        VkPipelineRasterizationProvokingVertexStateCreateInfoEXT pv = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT}; pv.provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
        VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO}; rs.polygonMode = VK_POLYGON_MODE_FILL; rs.lineWidth = 1.0f; if (D.has_pv) rs.pNext = &pv;
        VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO}; ds.maxDepthBounds = 1.0f;
        VkDynamicState dyn[32]; VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO}; dy.dynamicStateCount = pipe_dyn_list(dyn); dy.pDynamicStates = dyn;
        VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        VkGraphicsPipelineLibraryCreateInfoEXT gl = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
        gl.pNext = &ri; gl.flags = isfs ? VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT : VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT;
        VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gi.pNext = &gl; gi.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | (gpl_opt_on() ? VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT : 0); gi.stageCount = 1; gi.pStages = &st; gi.pDynamicState = &dy; gi.layout = g_ulayout;
        if (!isfs) { gi.pViewportState = &vp; gi.pRasterizationState = &rs; }
        if (isfs) gi.pDepthStencilState = &ds;
        VkPipelineCreateFlags2CreateInfoKHR f2 = {VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR};
        f2.flags = (VkPipelineCreateFlags2KHR)gi.flags | VK_PIPELINE_CREATE_2_CAPTURE_DATA_BIT_KHR; f2.pNext = gi.pNext; gi.pNext = &f2;
        VkPipeline p = NULL;
        if (vkCreateGraphicsPipelines(V.device, NULL, 1, &gi, NULL, &p) != VK_SUCCESS) { fail++; continue; }
        VkPipelineBinaryCreateInfoKHR ci = {VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR}; ci.pipeline = p;
        VkPipelineBinaryKHR hb = NULL; VkPipelineBinaryHandlesInfoKHR hi = {VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR};
        int ok = 0;
        if (cpb(V.device, &ci, NULL, &hi) == VK_SUCCESS && hi.pipelineBinaryCount == 1) {
            hi.pPipelineBinaries = &hb;
            if (cpb(V.device, &ci, NULL, &hi) == VK_SUCCESS) {
                VkPipelineBinaryDataInfoKHR di = {VK_STRUCTURE_TYPE_PIPELINE_BINARY_DATA_INFO_KHR}; di.pipelineBinary = hb;
                VkPipelineBinaryKeyKHR key = {VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR}; size_t sz = 0; uint8_t *data = NULL;
                if (gpd(V.device, &di, &key, &sz, NULL) == VK_SUCCESS && sz && (data = malloc(sz)) && gpd(V.device, &di, &key, &sz, data) == VK_SUCCESS) {
                    uint32_t ks = key.keySize; uint64_t s64 = sz;
                    fwrite(&v->spvh, 8, 1, f); fwrite(&isfs, 4, 1, f); fwrite(&ks, 4, 1, f); fwrite(key.key, 1, ks, f); fwrite(&s64, 8, 1, f); fwrite(data, 1, sz, f);
                    ok = 1; bytes += sz;
                }
                free(data); dpb(V.device, hb, NULL);
            }
        }
        VkReleaseCapturedPipelineDataInfoKHR rl = {VK_STRUCTURE_TYPE_RELEASE_CAPTURED_PIPELINE_DATA_INFO_KHR}; rl.pipeline = p; rcd(V.device, &rl, NULL);
        vkDestroyPipeline(V.device, p, NULL);
        if (ok) n++; else fail++;
    }
    fclose(f);
    printf("splat_pbin: SAVED %d stage binaries to cache/vk/pbin_test.bin (%.1f MB, failed %d) in %.1f s\n", n, bytes / 1048576.0, fail, (double)(tk() - t0) / (double)fq.QuadPart); fflush(stdout);
}
/* 2026-12-22, shader builder audit: SPLAT_STAGE_AUDIT=1 (at frame SPLAT_STAGE_AUDIT_AT, default 300) asks the pipeline
 * cache, for EVERY translated stage in <cache>/spv, whether its stage library is there, without compiling anything
 * (VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT): the stages the builder translated but whose library a
 * draw would still have to compile. List: logs/play/stage_audit.txt (spv, stage, bytes, in cache 1/0); tools/77 reads it.
 * The run ends when the audit is done. Same create info as stagelib_ensure (alone = 0). */
typedef struct { char (*name)[24]; int n; volatile LONG next, hit, miss, bad, other, slow, fill, filled; long fill_max, fill_min; volatile int32_t *stop; volatile LONG64 bytes_miss; FILE *out; SRWLOCK lk; } AuditJob;
static DWORD WINAPI audit_worker(LPVOID p) {
    AuditJob *a = p; char path[160];
    for (;;) {
        LONG i = InterlockedIncrement(&a->next) - 1; if (i >= a->n || a->slow) return 0;      /* slow: the driver compiled despite the flag: stop */
        if (a->stop && *a->stop == SB_STOP) return 0;      /* the builder's check pass: Stop in the launcher */
        /* a record of the current translator (stage/<s>_<vh>.st) whose stage gets a library (fits the universal layout),
         * not every file in spv/ (that folder keeps translations of older translator versions too) */
        {   int s = a->name[i][0] - '0'; uint64_t vh = strtoull(a->name[i] + 2, NULL, 16); StageRec r;
            if ((s != 0 && s != 1) || !stage_rec_read(s, vh, &r)) { InterlockedIncrement(&a->other); continue; }
            VStage t; memset(&t, 0, sizeof t); t.nsmp = r.nsmp; memcpy(t.smp, r.smp, sizeof t.smp);
            if (!stage_fits_universal(&t)) { InterlockedIncrement(&a->other); continue; }
            snprintf(path, sizeof path, "%s/spv/%016llx.spv", vkc_dir(), (unsigned long long)r.spv);
            snprintf(a->name[i], sizeof a->name[i], "%016llx", (unsigned long long)r.spv);
        }
        FILE *fp = fopen(path, "rb"); if (!fp) { InterlockedIncrement(&a->bad); continue; }
        fseek(fp, 0, SEEK_END); long n = ftell(fp); fseek(fp, 0, SEEK_SET);
        uint32_t *w = n > 20 && n % 4 == 0 ? malloc((size_t)n) : NULL;
        int ok = w && fread(w, 1, (size_t)n, fp) == (size_t)n && w[0] == 0x07230203; fclose(fp);
        int model = -1;
        for (long k = 5; ok && k < n / 4; ) { uint32_t op = w[k] & 0xffff, wc = w[k] >> 16; if (!wc) break; if (op == 15 && k + 1 < n / 4) { model = (int)w[k + 1]; break; } k += wc; }
        if (!ok || (model != 0 && model != 4)) { if (ok) InterlockedIncrement(&a->other); else InterlockedIncrement(&a->bad); free(w); continue; }
        int isfs = model == 4;
        VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO}; mi.codeSize = (size_t)n; mi.pCode = w;
        VkShaderModule mod = NULL;
        if (vkCreateShaderModule(V.device, &mi, NULL, &mod) != VK_SUCCESS) { InterlockedIncrement(&a->bad); free(w); continue; }
        free(w);
        VkPipelineShaderStageCreateInfo st = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        st.stage = isfs ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT; st.module = mod; st.pName = "main";
        VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO}; vp.viewportCount = 1; vp.scissorCount = 1;
        VkPipelineRasterizationProvokingVertexStateCreateInfoEXT pv = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT}; pv.provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
        VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO}; rs.polygonMode = VK_POLYGON_MODE_FILL; rs.lineWidth = 1.0f; if (D.has_pv) rs.pNext = &pv;
        VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO}; ds.maxDepthBounds = 1.0f;
        VkDynamicState dyn[32]; VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO}; dy.dynamicStateCount = pipe_dyn_list(dyn); dy.pDynamicStates = dyn;
        VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        VkGraphicsPipelineLibraryCreateInfoEXT gl = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
        gl.pNext = &ri; gl.flags = isfs ? VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT : VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT;
        VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gi.pNext = &gl; gi.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | (gpl_opt_on() ? VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT : 0) | VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
        gi.stageCount = 1; gi.pStages = &st; gi.pDynamicState = &dy; gi.layout = g_ulayout;
        if (!isfs) { gi.pViewportState = &vp; gi.pRasterizationState = &rs; } else gi.pDepthStencilState = &ds;
        VkPipeline lib = NULL; LONG64 c0 = tk(); LARGE_INTEGER cf; QueryPerformanceFrequency(&cf);
        VkResult r = vkCreateGraphicsPipelines(V.device, g_pcache, 1, &gi, NULL, &lib);
        if ((double)(tk() - c0) / (double)cf.QuadPart > 1.5) InterlockedIncrement(&a->slow);
        if (lib) { vkDestroyPipeline(V.device, lib, NULL); lib = NULL; }
        /* SPLAT_STAGE_AUDIT_FILL=<n>[,<max SPIR-V bytes>]: up to n missing ones are made now (compiled into the cache; the run
         * saves it at its end with SSBU_VK_PCSAVE=always) */
        if (r == VK_PIPELINE_COMPILE_REQUIRED && n <= a->fill_max && n > a->fill_min && InterlockedDecrement(&a->fill) >= 0) {
            gi.flags &= ~VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
            if (vkCreateGraphicsPipelines(V.device, g_pcache, 1, &gi, NULL, &lib) == VK_SUCCESS) { InterlockedIncrement(&a->filled); vkDestroyPipeline(V.device, lib, NULL); }
        }
        vkDestroyShaderModule(V.device, mod, NULL);
        int hit = r == VK_SUCCESS;
        if (hit) InterlockedIncrement(&a->hit); else if (r == VK_PIPELINE_COMPILE_REQUIRED) { InterlockedIncrement(&a->miss); InterlockedAdd64(&a->bytes_miss, n); } else InterlockedIncrement(&a->bad);
        AcquireSRWLockExclusive(&a->lk);
        fprintf(a->out, "%.16s %s %ld %d\n", a->name[i], isfs ? "fragment" : "vertex", n, hit ? 1 : r == VK_PIPELINE_COMPILE_REQUIRED ? 0 : -1);
        ReleaseSRWLockExclusive(&a->lk);
    }
}
/* the shader builder's check pass sets these (bld_check_pass); a test run takes them from the SPLAT_STAGE_AUDIT_* variables */
static struct { int set, threads; long fill, fill_min, fill_max; volatile int32_t *stop; const char *out; LONG filled, miss;
                void (*progress)(long done, long total, long missing, long filled, double secs); } g_au;      /* progress: every second (the launcher's panel) */
static void stage_audit(void) {
    if (!D.f13.pipelineCreationCacheControl) { printf("splat_audit: the device has no pipelineCreationCacheControl: cannot ask the cache without compiling; nothing done\n"); fflush(stdout); return; }
    gpl_universal();      /* 2026-12-22: the shared layout; a builder with nothing left to make reached the check pass before any stage library made it (g_ulayout NULL: every lookup missed, nothing compiled) */
    if (!g_ulayout) { printf("splat_audit: no shared pipeline layout: nothing done\n"); fflush(stdout); return; }
    char pat[160]; snprintf(pat, sizeof pat, "%s/stage/*.st", vkc_dir());
    WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(pat, &fd);
    AuditJob a; memset(&a, 0, sizeof a); InitializeSRWLock(&a.lk);
    int cap = 0;
    if (h != INVALID_HANDLE_VALUE) { do { if (strlen(fd.cFileName) != 21) continue; if (a.n == cap) { cap = cap ? cap * 2 : 65536; a.name = realloc(a.name, (size_t)cap * sizeof *a.name); } memcpy(a.name[a.n], fd.cFileName, 22); a.n++; } while (FindNextFileA(h, &fd)); FindClose(h); }
    {   const char *e = getenv("SPLAT_STAGE_AUDIT_FILL"); a.fill = e ? atol(e) : 0; a.fill_max = e && strchr(e, ',') ? atol(strchr(e, ',') + 1) : 1L << 30; }
    if (g_au.set) { a.fill = g_au.fill; a.fill_min = g_au.fill_min; a.fill_max = g_au.fill_max; a.stop = g_au.stop; }
    a.out = fopen(g_au.set && g_au.out ? g_au.out : "logs/play/stage_audit.txt", "w");
    if (!a.out || !a.n) { printf("splat_audit: no spv files or no output file\n"); fflush(stdout); free(a.name); if (a.out) fclose(a.out); return; }
    fprintf(a.out, "# spv stage bytes in_cache (1 yes, 0 no: a draw would compile it, -1 error)\n");
    printf("splat_audit: asking the pipeline cache about the %d stage records of the current translator (nothing is compiled)...\n", a.n); fflush(stdout);
    LONG64 t0 = tk(); LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    HANDLE th[16]; int nt = g_au.set ? g_au.threads : getenv("SPLAT_STAGE_AUDIT_THREADS") ? atoi(getenv("SPLAT_STAGE_AUDIT_THREADS")) : 12; if (nt < 1) nt = 1; if (nt > 16) nt = 16;      /* fewer for large fills (memory) */
    for (int i = 0; i < nt; i++) th[i] = CreateThread(NULL, 0, audit_worker, &a, 0, NULL);
    while (WaitForMultipleObjects(nt, th, TRUE, 1000) == WAIT_TIMEOUT)
        if (g_au.set && g_au.progress) g_au.progress(a.next < a.n ? a.next : a.n, a.n, a.miss, a.filled, (double)(tk() - t0) / (double)fq.QuadPart);
    for (int i = 0; i < nt; i++) CloseHandle(th[i]);
    g_au.filled = a.filled; g_au.miss = a.miss;
    fclose(a.out); free(a.name);
    {   /* SPLAT_STAGE_AUDIT_VERIFY=<n>: the n smallest "NOT" stages made the normal way (no fail flag), with the driver's
         * creation feedback: a HIT there = the fail-flag lookup is not to be trusted on this driver */
        int nv = getenv("SPLAT_STAGE_AUDIT_VERIFY") ? atoi(getenv("SPLAT_STAGE_AUDIT_VERIFY")) : 0;
        FILE *in = nv > 0 ? fopen("logs/play/stage_audit.txt", "r") : NULL;
        char ln[200], best[64][17]; long bsz[64]; int nb = 0; if (nv > 64) nv = 64;
        while (in && fgets(ln, sizeof ln, in)) {
            char nm[40], stg[16]; long sz; int inc;
            if (ln[0] == '#' || sscanf(ln, "%39s %15s %ld %d", nm, stg, &sz, &inc) != 4 || inc != 0 || strlen(nm) < 16) continue;
            { int dup = 0; for (int i = 0; i < nb; i++) if (!memcmp(best[i], nm, 16)) dup = 1; if (dup) continue; }      /* one stage can have several records */
            int at = nb < nv ? nb++ : -1;
            if (at < 0) { int w = 0; for (int i = 1; i < nb; i++) if (bsz[i] > bsz[w]) w = i; if (sz >= bsz[w]) continue; at = w; }
            memcpy(best[at], nm, 16); best[at][16] = 0; bsz[at] = sz;
        }
        if (in) fclose(in);
        int vh = 0, vc = 0;
        for (int i = 0; i < nb; i++) {
            char path[160]; snprintf(path, sizeof path, "%s/spv/%s.spv", vkc_dir(), best[i]);
            FILE *fp = fopen(path, "rb"); if (!fp) continue;
            fseek(fp, 0, SEEK_END); long n = ftell(fp); fseek(fp, 0, SEEK_SET); uint32_t *w = malloc((size_t)n);
            if (fread(w, 1, (size_t)n, fp) != (size_t)n) { fclose(fp); free(w); continue; } fclose(fp);
            int model = -1; for (long k = 5; k < n / 4; ) { uint32_t op = w[k] & 0xffff, wc = w[k] >> 16; if (!wc) break; if (op == 15) { model = (int)w[k + 1]; break; } k += wc; }
            VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO}; mi.codeSize = (size_t)n; mi.pCode = w;
            VkShaderModule mod = NULL; VkResult mr = vkCreateShaderModule(V.device, &mi, NULL, &mod); free(w); if (mr != VK_SUCCESS) continue;
            int isfs = model == 4;
            VkPipelineShaderStageCreateInfo st = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}; st.stage = isfs ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT; st.module = mod; st.pName = "main";
            VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO}; vp.viewportCount = 1; vp.scissorCount = 1;
            VkPipelineRasterizationProvokingVertexStateCreateInfoEXT pv = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT}; pv.provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
            VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO}; rs.polygonMode = VK_POLYGON_MODE_FILL; rs.lineWidth = 1.0f; if (D.has_pv) rs.pNext = &pv;
            VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO}; ds.maxDepthBounds = 1.0f;
            VkDynamicState dyn[32]; VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO}; dy.dynamicStateCount = pipe_dyn_list(dyn); dy.pDynamicStates = dyn;
            FbRec fb_all = {0, 0}, fb_st = {0, 0}; FbInfo fbi = {(VkStructureType)1000192000, NULL, &fb_all, 1, &fb_st};
            VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO}; ri.pNext = &fbi;
            VkGraphicsPipelineLibraryCreateInfoEXT gl = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
            gl.pNext = &ri; gl.flags = isfs ? VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT : VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT;
            VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
            gi.pNext = &gl; gi.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | (gpl_opt_on() ? VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT : 0);
            gi.stageCount = 1; gi.pStages = &st; gi.pDynamicState = &dy; gi.layout = g_ulayout;
            if (!isfs) { gi.pViewportState = &vp; gi.pRasterizationState = &rs; } else gi.pDepthStencilState = &ds;
            VkPipeline lib = NULL; LONG64 c0 = tk(); LARGE_INTEGER cf; QueryPerformanceFrequency(&cf);
            VkResult r = vkCreateGraphicsPipelines(V.device, g_pcache, 1, &gi, NULL, &lib);
            double ms = (double)(tk() - c0) * 1000.0 / (double)cf.QuadPart;
            int hit = (fb_all.flags & 1) && (fb_all.flags & 2);
            if (hit) vh++; else vc++;
            printf("splat_audit: verify %s %s %ld bytes: %s, %.1f ms (%s)\n", best[i], isfs ? "fragment" : "vertex", bsz[i], hit ? "pipeline-cache HIT" : "COMPILED", ms, vk_result_name(r));
            if (lib) vkDestroyPipeline(V.device, lib, NULL);
            vkDestroyShaderModule(V.device, mod, NULL);
        }
        if (nb) printf("splat_audit: verify: %d of the \"NOT\" stages were cache HITS when made normally, %d compiled%s\n", vh, vc, vh ? ": the fail-flag lookup misses entries that ARE in the cache (the audit's NOT count is not to be trusted)" : ": the audit is right");
    }
    if (getenv("SPLAT_STAGE_AUDIT_FILL")) printf("splat_audit: FILL: %ld missing stage libraries compiled into the pipeline cache now\n", (long)a.filled);
    if (a.slow) printf("splat_audit: STOPPED: a request took over 1.5 s (the driver compiles despite FAIL_ON_PIPELINE_COMPILE_REQUIRED); the counts below are partial\n");
    printf("splat_audit: %d records: %ld IN the pipeline cache, %ld NOT (%.1f MB of SPIR-V: a draw would compile them), %ld records left out (no library: outside the shared layout, or not a vertex / fragment stage), %ld errors; %.1f s\n",
           a.n, (long)a.hit, (long)a.miss, (double)a.bytes_miss / 1048576.0, (long)a.other, (long)a.bad, (double)(tk() - t0) / (double)fq.QuadPart);
    fflush(stdout);
}
static void pbin_bench(int n) {
    if (D.has_pbin && getenv("SPLAT_PBIN_SAVE") && atoi(getenv("SPLAT_PBIN_SAVE"))) { pbin_save_all(); return; }
    if (pbin_load_on()) { printf("splat_pbin: LOAD run: %lld stage libraries made from their binary, %lld failed (made from the cache instead)\n", (long long)g_pb_used, (long long)g_pb_fail); fflush(stdout); return; }
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq); double ms = 1000.0 / (double)fq.QuadPart;
    if (!D.has_pbin) { printf("splat_pbin: the device has no usable VK_KHR_pipeline_binary (+ maintenance5): nothing measured\n"); fflush(stdout); return; }
    PFN_vkCreatePipelineBinariesKHR cpb = (PFN_vkCreatePipelineBinariesKHR)vkGetDeviceProcAddr(V.device, "vkCreatePipelineBinariesKHR");
    PFN_vkGetPipelineBinaryDataKHR gpd = (PFN_vkGetPipelineBinaryDataKHR)vkGetDeviceProcAddr(V.device, "vkGetPipelineBinaryDataKHR");
    PFN_vkDestroyPipelineBinaryKHR dpb = (PFN_vkDestroyPipelineBinaryKHR)vkGetDeviceProcAddr(V.device, "vkDestroyPipelineBinaryKHR");
    PFN_vkReleaseCapturedPipelineDataKHR rcd = (PFN_vkReleaseCapturedPipelineDataKHR)vkGetDeviceProcAddr(V.device, "vkReleaseCapturedPipelineDataKHR");
    if (!cpb || !gpd || !dpb || !rcd) { printf("splat_pbin: entry points missing\n"); return; }
    if (n <= 0) n = 500;
    VStage **list = calloc((size_t)n, sizeof *list); int m = 0;
    EnterCriticalSection(&g_sh_lock);
    for (int i = 0; i < 4096 && m < n; i++) for (VStage *v = g_vstage[i]; v && m < n; v = v->next) if (v->lib && v->lib_state == 2 && v->mod && (v->stage == 0 || v->stage == 1)) list[m++] = v;
    LeaveCriticalSection(&g_sh_lock);
    typedef struct { uint8_t *data; size_t size; VkPipelineBinaryKeyKHR key; int ok; } Bin;
    Bin *bins = calloc((size_t)m, sizeof *bins);
    LONG64 ta = 0, tb = 0, tc = 0, tcap = 0; int fail_a = 0, fail_b = 0, fail_cap = 0, fail_c = 0; size_t bytes = 0;
    for (int pass = 0; pass < 4; pass++) for (int k = 0; k < m; k++) {      /* 0 cache, 1 no cache, 2 capture, 3 from binary */
        VStage *v = list[k]; int isfs = v->stage == 1;
        VkPipelineShaderStageCreateInfo st = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        st.stage = isfs ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT; st.module = v->mod; st.pName = "main";
        VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO}; vp.viewportCount = 1; vp.scissorCount = 1;
        VkPipelineRasterizationProvokingVertexStateCreateInfoEXT pv = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT}; pv.provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
        VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO}; rs.polygonMode = VK_POLYGON_MODE_FILL; rs.lineWidth = 1.0f; if (D.has_pv) rs.pNext = &pv;
        VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO}; ds.maxDepthBounds = 1.0f;
        VkDynamicState dyn[32]; VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO}; dy.dynamicStateCount = pipe_dyn_list(dyn); dy.pDynamicStates = dyn;
        VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        VkGraphicsPipelineLibraryCreateInfoEXT gl = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
        gl.pNext = &ri; gl.flags = isfs ? VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT : VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT;
        VkPipelineCreateFlags2CreateInfoKHR f2 = {VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR};
        VkPipelineBinaryInfoKHR bi = {VK_STRUCTURE_TYPE_PIPELINE_BINARY_INFO_KHR};
        VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gi.pNext = &gl; gi.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | (gpl_opt_on() ? VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT : 0); gi.stageCount = 1; gi.pStages = &st; gi.pDynamicState = &dy; gi.layout = g_ulayout;
        if (!isfs) { gi.pViewportState = &vp; gi.pRasterizationState = &rs; }
        if (isfs) gi.pDepthStencilState = &ds;
        VkPipelineBinaryKHR hb[4]; uint32_t nb = 0;
        if (pass == 2) { f2.flags = (VkPipelineCreateFlags2KHR)gi.flags | VK_PIPELINE_CREATE_2_CAPTURE_DATA_BIT_KHR; f2.pNext = gi.pNext; gi.pNext = &f2; }
        if (pass == 3) {
            if (!bins[k].ok) continue;
            VkPipelineBinaryDataKHR bd = {bins[k].size, bins[k].data};
            VkPipelineBinaryKeysAndDataKHR kd = {1, &bins[k].key, &bd};
            VkPipelineBinaryCreateInfoKHR ci = {VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR}; ci.pKeysAndDataInfo = &kd;
            VkPipelineBinaryHandlesInfoKHR hi = {VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR}; hi.pipelineBinaryCount = 1; hi.pPipelineBinaries = hb;
            LONG64 t0 = tk();
            if (cpb(V.device, &ci, NULL, &hi) != VK_SUCCESS) { fail_c++; continue; }
            nb = 1; bi.binaryCount = 1; bi.pPipelineBinaries = hb; bi.pNext = gi.pNext; gi.pNext = &bi;
            VkPipeline p = NULL; VkResult r = vkCreateGraphicsPipelines(V.device, NULL, 1, &gi, NULL, &p);
            tc += tk() - t0;
            if (r != VK_SUCCESS) fail_c++;
            if (p) vkDestroyPipeline(V.device, p, NULL);
            for (uint32_t q = 0; q < nb; q++) dpb(V.device, hb[q], NULL);
            continue;
        }
        VkPipeline p = NULL; LONG64 t0 = tk();
        VkResult r = vkCreateGraphicsPipelines(V.device, pass == 0 ? g_pcache : NULL, 1, &gi, NULL, &p);
        LONG64 dt = tk() - t0;
        if (pass == 0) { ta += dt; if (r) fail_a++; } else if (pass == 1) { tb += dt; if (r) fail_b++; } else tcap += dt;
        if (pass == 2 && r == VK_SUCCESS) {      /* the binary of this library, kept in memory for pass 3 */
            VkPipelineBinaryCreateInfoKHR ci = {VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR}; ci.pipeline = p;
            VkPipelineBinaryHandlesInfoKHR hi = {VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR};
            if (cpb(V.device, &ci, NULL, &hi) == VK_SUCCESS && hi.pipelineBinaryCount == 1) {
                hi.pPipelineBinaries = hb; cpb(V.device, &ci, NULL, &hi);
                VkPipelineBinaryDataInfoKHR di = {VK_STRUCTURE_TYPE_PIPELINE_BINARY_DATA_INFO_KHR}; di.pipelineBinary = hb[0];
                bins[k].key.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR; size_t sz = 0;
                if (gpd(V.device, &di, &bins[k].key, &sz, NULL) == VK_SUCCESS && sz && (bins[k].data = malloc(sz)) && gpd(V.device, &di, &bins[k].key, &sz, bins[k].data) == VK_SUCCESS) { bins[k].size = sz; bins[k].ok = 1; bytes += sz; }
                dpb(V.device, hb[0], NULL);
            }
            if (!bins[k].ok) fail_cap++;
            VkReleaseCapturedPipelineDataInfoKHR rl = {VK_STRUCTURE_TYPE_RELEASE_CAPTURED_PIPELINE_DATA_INFO_KHR}; rl.pipeline = p; rcd(V.device, &rl, NULL);
        } else if (pass == 2) fail_cap++;
        if (p) vkDestroyPipeline(V.device, p, NULL);
    }
    int nc = 0; for (int k = 0; k < m; k++) nc += bins[k].ok;
    printf("splat_pbin: %d stage libraries made again: (a) from the pipeline cache %.3f ms each (failed %d) | (b) no cache, the driver's own disk cache only %.3f ms each (failed %d) | "
           "(c) from a pipeline binary %.3f ms each (%d binaries, failed %d; %.1f KB each) | capture %.3f ms each (failed %d) | 13.6k at start: (a) %.1f s, (c) %.1f s of worker time\n",
           m, m ? ta * ms / m : 0, fail_a, m ? tb * ms / m : 0, fail_b, nc ? tc * ms / nc : 0, nc, fail_c, nc ? bytes / 1024.0 / nc : 0, m ? tcap * ms / m : 0, fail_cap,
           m ? ta * ms / m * 13.6 : 0, nc ? tc * ms / nc * 13.6 : 0);
    fflush(stdout);
    for (int k = 0; k < m; k++) free(bins[k].data);
    free(bins); free(list);
}
static void gpl_destroy(void) {
    for (int i = 0; i < 4096; i++) for (VStage *v = g_vstage[i]; v; v = v->next) { if (v->lib) { vkDestroyPipeline(V.device, v->lib, NULL); v->lib = NULL; } if (v->lib2) { vkDestroyPipeline(V.device, v->lib2, NULL); v->lib2 = NULL; } }
    if (g_ulayout) { vkDestroyPipelineLayout(V.device, g_ulayout, NULL); vkDestroyDescriptorSetLayout(V.device, g_udl[0], NULL); vkDestroyDescriptorSetLayout(V.device, g_udl[1], NULL); g_ulayout = NULL; }
    for (int i = 0; i < 1024; i++) for (PairLib *l = g_plib[i], *n; l; l = n) { n = l->next; if (l->lib) vkDestroyPipeline(V.device, l->lib, NULL); if (l->layout) vkDestroyPipelineLayout(V.device, l->layout, NULL); for (int k = 0; k < 2; k++) if (l->dl[k]) vkDestroyDescriptorSetLayout(V.device, l->dl[k], NULL); free(l); g_plib[i] = NULL; }
    for (int i = 0; i < g_nolib; i++) vkDestroyPipeline(V.device, g_olib[i].lib, NULL);
    g_nolib = 0;
    for (int i = 0; i < 3; i++) if (g_vilib[i]) { vkDestroyPipeline(V.device, g_vilib[i], NULL); g_vilib[i] = NULL; }
}
/* A pipeline linked at once from libraries is not optimised across its stages (run s9g2n1, NVIDIA: 3.3 ms of GPU time per
 * fight frame against 1.6 ms). So every pipeline linked from stage libraries is linked AGAIN by a worker with
 * VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION (a full compilation, background queue) and the handle is exchanged; the first
 * one stays alive until shutdown (command buffers in flight use it). SSBU_VK_GPL_OPT=0 turns this off. */
static void gpl_opt_push(struct Pipe *p);          /* g_sh_lock held (defined after the job queue) */
static LONG64 g_gpl_opt_q, g_gpl_opt_n, g_gpl_opt_tk;
static int g_m4_quit;
/* MEASURED (runs s9g3n1 / s9g3i1 against s9g2n1 / s9g2i1, first runs): OFF by default. It cost 195 s (NVIDIA) and 304 s
 * (Intel) of worker time in one run, the GPU time per fight frame did not change (NVIDIA 3.23 against 3.34 ms, Intel 8.60
 * against 8.80) and the holds went UP (16 / 744 ms against 13 / 732 ms; Intel 53 / 2,055 ms against 37 / 1,199 ms). A second
 * run has the normal GPU time without it (s9g2n2: 1.59 ms), so the higher first-run number is not the missing optimisation. */
static int gpl_opt_on(void) { static int on = -1; if (on < 0) on = getenv("SSBU_VK_GPL_OPT") && atoi(getenv("SSBU_VK_GPL_OPT")); return on; }
static void gpl_optimise(Pipe *p) {                /* a worker */
    const PKey *k = &p->k;
    LONG64 t0 = tk();
    int n = 0;
    VkPipeline libs[4], opt = NULL;
    libs[n++] = gpl_vilib(k->topo_class < 3 ? k->topo_class : 2);
    libs[n++] = p->fs ? p->vs->lib : p->vs->lib2;
    if (p->fs) libs[n++] = p->fs->lib;
    libs[n++] = gpl_olib(k);
    for (int i = 0; i < n; i++) if (!libs[i]) return;
    VkPipelineLibraryCreateInfoKHR pli = {VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR};
    pli.libraryCount = (uint32_t)n; pli.pLibraries = libs;
    VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gi.pNext = &pli; gi.layout = g_ulayout; gi.flags = VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT;
    LONG64 t_dirty = tk();
    if (pw_graphics(g_pcache, &gi, &opt) != VK_SUCCESS || !opt) return;
    pc_dirty_time(t_dirty);
    p->p_fast = InterlockedExchangePointer((void *volatile *)&p->p, opt);
    InterlockedIncrement64(&g_gpl_opt_n); InterlockedAdd64(&g_gpl_opt_tk, tk() - t0);
}
/* Makes the pipeline of p->k (any thread, no lock: the device calls are thread-safe, the pipeline cache is synchronised by
 * the driver), then marks it made. Returns the milliseconds it took. */
static double pipe_build_inner(Pipe *p);
/* Splat2nRecomp: pipe_build timed; a build over 2 s (AMD's compiler took 323 s on one, E015) is reported with its stages'
 * SPIR-V hashes (= names of the SPLAT_GLSL_DUMP files) */
static double pipe_build(Pipe *p) {
    VStage *vs = p->vs, *fs = p->fs;
    uint64_t hv = vs ? vs->spvh : 0, hf = fs ? fs->spvh : 0;
    double ms = pipe_build_inner(p);
    if (ms > 2000.0) { printf("splat_slowpipe: %.0f ms, vertex %016llx fragment %016llx (thread %lu)\n", ms, (unsigned long long)hv, (unsigned long long)hf, GetCurrentThreadId()); fflush(stdout); }
    return ms;
}
static double pipe_build_inner(Pipe *p) {
    const PKey *k = &p->k;
    VStage *vs = p->vs, *fs = p->fs;
    LONG64 t0 = tk();
    if (D.has_gpl && gpl_sep() && !k->sshade && stage_fits_universal(vs) && (!fs || stage_fits_universal(fs))) {      /* session 9, SSBU_VK_GPL=2: linked from one library per stage */
        int how, how2 = 0, n = 0;
        VkPipeline libs[4];
        libs[n++] = gpl_vilib(k->topo_class < 3 ? k->topo_class : 2);
        libs[n++] = stagelib_ensure(vs, !fs, &how);
        if (fs) libs[n++] = stagelib_ensure(fs, 0, &how2);
        libs[n++] = gpl_olib(k);
        if (how2 == 1 || how == 1) how = 1; else if (how2 == 2 || how == 2) how = 2;
        LONG64 t1 = tk();
        VkPipelineLibraryCreateInfoKHR pli = {VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR};
        pli.libraryCount = (uint32_t)n; pli.pLibraries = libs;
        VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gi.pNext = &pli; gi.layout = g_ulayout;
        FbRec fb_all = {0, 0};
        FbInfo fbi = {(VkStructureType)1000192000, NULL, &fb_all, 0, NULL};
        pli.pNext = &fbi;
        VkResult r = pw_graphics(g_pcache, &gi, &p->p);
        if (r != VK_SUCCESS) vkd_fail("vkCreateGraphicsPipelines, link of stage libraries (vertex stage %u, fragment stage %u, %d colour targets, depth format %d): %s", k->vs, k->fs, k->ncolor, k->dfmt, vk_result_name(r));
        LONG64 dt = tk() - t1;
        fb_note(1, &fb_all, dt);
        p->layout = g_ulayout; p->dl[0] = g_udl[0]; p->dl[1] = g_udl[1]; p->nb[0] = 66; p->nb[1] = 128; p->push0 = 0; p->libbed = 1; p->lib_how = (uint8_t)how;
        InterlockedIncrement64(&R.pipelines);
        if (rt_side()) { g_gpl_dlink++; g_gpl_dlink_tk += dt; if (dt > g_gpl_dlink_max) g_gpl_dlink_max = dt; if (g_in_fight) g_gpl_dlink_fight++; }
        else { InterlockedIncrement64(&g_gpl_link); InterlockedAdd64(&g_gpl_link_tk, dt); }
        EnterCriticalSection(&g_sh_lock);
        p->state = 2;
        if (gpl_opt_on() && !g_m4_quit) gpl_opt_push(p);      /* the same pipeline again, optimised across its stages, on a worker */
        WakeAllConditionVariable(&g_sh_cv);
        LeaveCriticalSection(&g_sh_lock);
        { LARGE_INTEGER fq; QueryPerformanceFrequency(&fq); return (double)(tk() - t0) * 1000.0 / (double)fq.QuadPart; }
    }
    if (D.has_gpl) {                               /* session 9: linked from libraries */
        int how;
        PairLib *l = pairlib_ensure(vs, fs, k->samples, k->sshade, &how);
        VkPipeline libs[3];
        libs[0] = gpl_vilib(k->topo_class < 3 ? k->topo_class : 2); libs[1] = l->lib; libs[2] = gpl_olib(k);
        LONG64 t1 = tk();
        VkPipelineLibraryCreateInfoKHR pli = {VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR};
        pli.libraryCount = 3; pli.pLibraries = libs;
        VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gi.pNext = &pli; gi.layout = l->layout;
        VkResult r = pw_graphics(g_pcache, &gi, &p->p);
        if (r != VK_SUCCESS) vkd_fail("vkCreateGraphicsPipelines, link of libraries (vertex stage %u, fragment stage %u, %d colour targets, depth format %d): %s", k->vs, k->fs, k->ncolor, k->dfmt, vk_result_name(r));
        LONG64 dt = tk() - t1;
        p->layout = l->layout; p->dl[0] = l->dl[0]; p->dl[1] = l->dl[1]; p->nb[0] = l->nb[0]; p->nb[1] = l->nb[1]; p->push0 = l->push0; p->libbed = 1; p->lib_how = (uint8_t)how;
        InterlockedIncrement64(&R.pipelines);
        if (rt_side()) { g_gpl_dlink++; g_gpl_dlink_tk += dt; if (dt > g_gpl_dlink_max) g_gpl_dlink_max = dt; if (g_in_fight) g_gpl_dlink_fight++; }
        else { InterlockedIncrement64(&g_gpl_link); InterlockedAdd64(&g_gpl_link_tk, dt); }
        EnterCriticalSection(&g_sh_lock);
        p->state = 2;
        WakeAllConditionVariable(&g_sh_cv);
        LeaveCriticalSection(&g_sh_lock);
        { LARGE_INTEGER fq; QueryPerformanceFrequency(&fq); return (double)(tk() - t0) * 1000.0 / (double)fq.QuadPart; }
    }
    VkDescriptorSetLayoutBinding b0[80], b1[140];
    layout_bindings(vs, 0, b0, &p->nb[0], b1, &p->nb[1]);
    if (fs) layout_bindings(fs, 1, b0, &p->nb[0], b1, &p->nb[1]);
    for (int i = 0; i < 2; i++) {
        VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = (uint32_t)p->nb[i]; li.pBindings = i ? b1 : b0;
        if (i == 0 && D.has_push && p->nb[0] <= 32) { li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR; p->push0 = 1; }      /* 32: the smallest maxPushDescriptors a device may have */
        VKC(vkCreateDescriptorSetLayout(V.device, &li, NULL, &p->dl[i]));
    }
    VkPushConstantRange pc = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
    VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 2; pl.pSetLayouts = p->dl; pl.pushConstantRangeCount = 1; pl.pPushConstantRanges = &pc;
    VKC(vkCreatePipelineLayout(V.device, &pl, NULL, &p->layout));

    VkPipelineShaderStageCreateInfo st[2];
    memset(st, 0, sizeof st);
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vs->mod; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fs ? fs->mod : NULL; st[1].pName = "main";
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = k->topo_class == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : k->topo_class == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1; vp.scissorCount = 1;
    VkPipelineRasterizationProvokingVertexStateCreateInfoEXT pv = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT};
    pv.provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = D.has_eds3 ? VK_POLYGON_MODE_FILL : k->poly == 0 ? VK_POLYGON_MODE_POINT : k->poly == 1 ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL; rs.depthClampEnable = k->dclamp; rs.lineWidth = 1.0f;
    if (D.has_pv) rs.pNext = &pv;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    VkSampleMask smask = D.has_eds3 ? 0xffffffffu : k->sample_mask;
    ms.rasterizationSamples = (VkSampleCountFlagBits)(k->samples ? k->samples : 1); ms.alphaToCoverageEnable = k->a2c; ms.pSampleMask = &smask;
    if (k->sshade == 1 && D.f2.features.sampleRateShading) { ms.sampleShadingEnable = VK_TRUE; ms.minSampleShading = 1.0f; }
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    ds.maxDepthBounds = 1.0f;
    VkPipelineColorBlendAttachmentState ba[8];
    memset(ba, 0, sizeof ba);
    for (int i = 0; i < k->ncolor; i++) {
        const uint8_t *b = k->blend[i];
        ba[i].blendEnable = k->blend_on >> i & 1; ba[i].colorWriteMask = D.has_eds3 ? 15 : (k->chanmask >> (i * 4)) & 15;
        ba[i].srcColorBlendFactor = blend_factor(b[0]); ba[i].dstColorBlendFactor = blend_factor(b[1]); ba[i].srcAlphaBlendFactor = blend_factor(b[2]); ba[i].dstAlphaBlendFactor = blend_factor(b[3]);
        ba[i].colorBlendOp = blend_op(b[4]); ba[i].alphaBlendOp = blend_op(b[5]);
    }
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = k->ncolor; cb.pAttachments = ba;
    if (k->logic != 3 && D.f2.features.logicOp) { cb.logicOpEnable = VK_TRUE; cb.logicOp = (VkLogicOp)(k->logic & 15); }
    VkDynamicState dyn[32] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_LINE_WIDTH, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
        VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE,
        VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE, VK_DYNAMIC_STATE_VERTEX_INPUT_EXT};
    uint32_t ndyn = 20;
    if (D.has_eds3) {
        dyn[ndyn++] = VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT; dyn[ndyn++] = VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT; dyn[ndyn++] = VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT; dyn[ndyn++] = VK_DYNAMIC_STATE_POLYGON_MODE_EXT;
        dyn[ndyn++] = VK_DYNAMIC_STATE_ALPHA_TO_COVERAGE_ENABLE_EXT; dyn[ndyn++] = VK_DYNAMIC_STATE_SAMPLE_MASK_EXT;
        if (D.f2.features.depthClamp) dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT;
    }
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = ndyn; dy.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    VkFormat cf[8];
    for (int i = 0; i < 8; i++) cf[i] = (VkFormat)k->cfmt[i];
    ri.colorAttachmentCount = k->ncolor; ri.pColorAttachmentFormats = cf;
    if (fmt_aspect((VkFormat)k->dfmt) & VK_IMAGE_ASPECT_DEPTH_BIT) ri.depthAttachmentFormat = (VkFormat)k->dfmt;
    if (k->dfmt && (fmt_aspect((VkFormat)k->dfmt) & VK_IMAGE_ASPECT_STENCIL_BIT)) ri.stencilAttachmentFormat = (VkFormat)k->dfmt;
    VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gi.pNext = &ri; gi.stageCount = fs ? 2 : 1; gi.pStages = st; gi.pInputAssemblyState = &ia; gi.pViewportState = &vp; gi.pRasterizationState = &rs; gi.pMultisampleState = &ms;
    gi.pDepthStencilState = &ds; gi.pColorBlendState = &cb; gi.pDynamicState = &dy; gi.layout = p->layout; NVK_VI_PIPE(k, dyn, &gi)
    VkResult r = pw_graphics(g_pcache, &gi, &p->p);
    if (r != VK_SUCCESS) vkd_fail("vkCreateGraphicsPipelines (vertex stage %u, fragment stage %u, %d colour targets, depth format %d): %s", k->vs, k->fs, k->ncolor, k->dfmt, vk_result_name(r));
    InterlockedIncrement64(&R.pipelines);
    EnterCriticalSection(&g_sh_lock);
    p->state = 2;
    WakeAllConditionVariable(&g_sh_cv);
    LeaveCriticalSection(&g_sh_lock);
    { LARGE_INTEGER fq; QueryPerformanceFrequency(&fq); return (double)(tk() - t0) * 1000.0 / (double)fq.QuadPart; }
}
/* ..\cache\vk\pipes.bin: every pipeline key a draw on this PC ever USED, with its stages named by their variant hashes.
 * Read at start by the workers. A predicted pipeline is written here only when a draw uses it. */
typedef struct { uint32_t magic, compute; uint64_t vs_h, fs_h; PKey k; } PipeRec;
#define PIPEREC_MAGIC (0x31455049u + MX_VK_VERSION)
static void piperec_append(const PKey *k, VStage *vs, VStage *fs, int compute) {
    PipeRec r;
    memset(&r, 0, sizeof r);
    r.magic = PIPEREC_MAGIC; r.compute = (uint32_t)compute; r.vs_h = vs->h; r.fs_h = fs ? fs->h : 0;
    if (k) { r.k = *k; r.k.vs = r.k.fs = 0; }
    FILE *fp = fopen(vkc_file(VK_PIPES_BIN), "ab");
    if (fp) { fwrite(&r, 1, sizeof r, fp); fclose(fp); }
}
/* 2026-12-09 (user: "keep logging dips through the play logs, and add those to startup"): ..\cache\vk\pipes_hot.bin, the
 * pipelines a draw had to WAIT for (a worker was still making it) or made itself with a stage library it had to compile
 * or wait for. Same records as pipes.bin. At start they are made FIRST and the first frame waits for them (capped by
 * SPLAT_HOT_WAIT_MS, default 30000): a one-time wait at the loading instead of a dip in play. Render thread only. */
static LONG64 g_hot_new;
static void pipe_hot_note(Pipe *p) {
    if (p->hot || !p->vs) return;
    p->hot = 1; g_hot_new++;
    PipeRec r;
    memset(&r, 0, sizeof r);
    r.magic = PIPEREC_MAGIC; r.vs_h = p->vs->h; r.fs_h = p->fs ? p->fs->h : 0; r.k = p->k; r.k.vs = r.k.fs = 0;
    FILE *fp = fopen(vkc_file("pipes_hot.bin"), "ab");
    if (fp) { fwrite(&r, 1, sizeof r, fp); fclose(fp); }
}

/* ---- prediction: pass signatures seen so far, and the stage pairs the game handed over */
typedef struct { PKey k; int uses; } Sig;          /* k with vs = fs = 0, triangles, no sample shading */
typedef struct PairRec { VStage *vs, *fs; uint8_t drawn, npred, sshade; int16_t cont; uint64_t sigs, used; struct PairRec *next, *all; } PairRec;      /* cont: 1 + index of the shader container the pair was found in (session 6), used: the pass signatures draws used it with */
static Sig g_sig[64];
static int g_nsig, g_predict;
static PairRec *g_pair_tab[1024], *g_pair_all;
static PairRec *pair_get(VStage *vs, VStage *fs) {                 /* g_sh_lock held */
    unsigned h = (vs->id * 2654435761u ^ (fs ? fs->id * 40503u : 0)) & 1023;
    PairRec *r;
    for (r = g_pair_tab[h]; r; r = r->next) if (r->vs == vs && r->fs == fs) return r;
    r = calloc(1, sizeof *r);
    r->vs = vs; r->fs = fs; r->next = g_pair_tab[h]; g_pair_tab[h] = r; r->all = g_pair_all; g_pair_all = r;
    return r;
}
static int sig_note(const PKey *k, int *idx) {     /* g_sh_lock held: the index of the signature when it is NEW, else -1; *idx: its index either way (-1: table full) */
    PKey s = *k;
    s.vs = s.fs = 0; s.topo_class = 2; s.sshade = 0;
    for (int i = 0; i < g_nsig; i++) if (!memcmp(&g_sig[i].k, &s, sizeof s)) { g_sig[i].uses++; *idx = i; return -1; }
    *idx = -1;
    if (g_nsig == 64) return -1;
    g_sig[g_nsig].k = s; g_sig[g_nsig].uses = 1;
    *idx = g_nsig;
    return g_nsig++;
}
static void cont_learn(PairRec *pr);
static void gpl_shared_vs(VStage *vs);
/* ---- the job queue of the workers */
typedef struct Job { struct Job *next; int kind, sshade, cont, has[3], prep; /* prep (session 10): a variation of the preparation (queue g_pq) */ Pipe *pipe; VStage *lvs, *lfs; /* kind 5 (session 9): the pair library of these two stages */ PKey k; uint32_t key0[4], key1[4]; SSrc src[3]; uint64_t cbase, csize, cobase; /* kind 4 (session 7): a copy of a container to walk, its size, the address it was copied from */ LONG64 wt; int gfrom; /* Splat2nRecomp 2026-12-07: the job's estimated cost (stage_wt), and 1 / 2 = it waits on the giant queue g_gq for the background / preparation queue */ int vlf; /* 2026-12-08 (E056): 1 + the container file it was walked from (its vertex layouts, vertex_layouts.txt), 0 = none */ int bfile; /* 2026-12-08, the shader builder: 1 + container file + (group << 16), 0 = not its job */ uint8_t data[1]; } Job;      /* kind: 0 a program handed over, 1 one pipeline, 2 the stages and the pipeline of a draw the look-ahead met */
static Job *g_jq_head, *g_jq_tail, *g_bq_head, *g_bq_tail;      /* g_bq: the background queue (container scan, session 6): taken only when g_jq is empty */
static LONG64 g_jq_queued, g_jq_done, g_bq_queued, g_bq_done;
/* Session 10, the PREPARATION queue: every variation of every container of the game's data (prep_main, end of this file).
 * A worker takes from it only when the two queues above are empty, so whatever the game itself hands over or announces
 * (a fight's containers, at its loading screen) always goes first; nobody waits for this queue (not the barrier, not a
 * caller of nvnProgramSetShaders). */
static Job *g_pq_head, *g_pq_tail;
static LONG64 g_pq_queued, g_pq_done, g_pq_running;
static int g_prep_state, g_prep_fight_cap = 0 /* run s10n2: 4 workers at the lowest priority compiling libraries during the fight = 35 frames per second (the render thread in "present": the driver), so the preparation PAUSES near a fight */, g_prep_cap = 8, g_prep_keep = 0;     /* state: 0 not started, 1 running, 2 finished, 3 no container source, 4 done by an earlier run; caps: workers on this queue at a time (in a fight / otherwise: the others stay free, at normal priority, for what the game hands over; run s10n1 had all 16 on it at low priority on a busy PC and the game's own programs waited 101 s); keep: the first n containers are made INTO MEMORY (stage + library stay), the rest into the cache only */
static HANDLE g_prep_thread;
static LONG64 g_pk_queued, g_pk_done, g_bar_keep_n, g_bar_keep_tk;      /* the jobs of the containers made into memory (prep == 1) */
static volatile LONG g_bld_pause;                  /* 2026-12-08: the shader builder (bld_main, below): workers take no new job */
static void bld_job_done(int bf, LONG64 wt, int giant);
static volatile LONG g_prep_urgent;                /* a loading screen waits for them: every worker, normal priority */
static LONG64 g_prep_t0, g_prep_t1, g_prep_vars, g_prep_fight_frames, g_boosts;
static int g_prep_nfiles, g_prep_read, g_prep_bad;
static void prep_start(void);
static void prep_line(const char *what);
static void job_push_prep(Job *j) {                /* g_sh_lock held; j->prep set by the caller: 1 into memory, 2 into the cache only */
    j->next = NULL;
    if (j->prep == 1) g_pk_queued++;
    if (g_pq_tail) g_pq_tail->next = j; else g_pq_head = j;
    g_pq_tail = j; g_pq_queued++;
    WakeConditionVariable(&g_jq_cv);
}
static void job_push_bg(Job *j) {                  /* g_sh_lock held */
    j->next = NULL;
    if (g_bq_tail) g_bq_tail->next = j; else g_bq_head = j;
    g_bq_tail = j; g_bq_queued++;
    WakeConditionVariable(&g_jq_cv);
}
static void job_push_front(Job *j);
static void job_copy_src(Job *j, uint8_t **d, int i, const SSrc *s);
static void skip_queue_stage(const SSrc *src, const uint32_t *key, uint32_t fo) {      /* render thread, no lock held: the stage a skipped draw needs, to the front of the workers' queue (once) */
    static uint64_t asked[2048]; static int nasked;
    uint64_t id = fnv(fnv(ssrc_hb(src), key, 16), &fo, 4) ^ (uint64_t)src->stage;
    for (int i = 0; i < nasked; i++) if (asked[i] == id) return;
    if (nasked < 2048) asked[nasked++] = id;
    Job *j = calloc(1, sizeof *j + (size_t)src->code_len + src->cdata_size + 16);
    uint8_t *d = j->data;
    j->kind = 7; j->sshade = (int)fo; memcpy(j->key1, key, 16);
    job_copy_src(j, &d, 1, src);
    EnterCriticalSection(&g_sh_lock);
    job_push_front(j);
    LeaveCriticalSection(&g_sh_lock);
}
static void gpl_opt_push(Pipe *p) { Job *j = calloc(1, sizeof *j); j->kind = 6; j->pipe = p; g_gpl_opt_q++; job_push_bg(j); }
static int g_m4_on, g_m4_quit, g_scan_on;
static LONG64 g_m4_known, g_m4_new;
static int g_m4_newonly;                          /* SSBU_VK_HANDOVER=new: only programs with a stage never translated before (no .var record) */
static LONG64 g_scan_jobs, g_scan_pipes, g_cs_pairs;
static volatile LONG g_in_fight;
static struct { int w, h, ncol, cf, df, lv; long long n, fight, first; } g_rtlog[256];      /* SSBU_VK_RTLOG=1: render-target sizes (nvn_vk_draw.c, where a pass begins) */
static int g_rtlog_n;
static int g_ncont, g_cscan, g_cscan_log, g_cpredict, g_game_tables = 1;     /* the container scan (end of this file) */
static LONG64 g_cs_scans, g_cs_vars, g_cs_jobs, g_cs_tk, g_cs_pred, g_cs_bytes;
static LONG64 g_cs_neg_hit, g_cs_neg_ext, g_cs_search, g_cs_gaveup;      /* session 8: the container search's negative intervals and time budget */
static uint64_t g_cscan_reach = 64, g_cscan_step = 0x1000;    /* MB searched below a control section for the header of its container, and the alignment a header is looked for at (SSBU_VK_CSCAN_STEP) */
static void job_push(Job *j) {                     /* g_sh_lock held */
    j->next = NULL;
    if (g_jq_tail) g_jq_tail->next = j; else g_jq_head = j;
    g_jq_tail = j; g_jq_queued++;
    WakeConditionVariable(&g_jq_cv);
}
static void job_push_front(Job *j) {               /* g_sh_lock held: needed by the batch about to be replayed */
    j->next = g_jq_head;
    g_jq_head = j;
    if (!g_jq_tail) g_jq_tail = j;
    g_jq_queued++;
    WakeConditionVariable(&g_jq_cv);
}
static void job_copy_src(Job *j, uint8_t **d, int i, const SSrc *s) {
    j->has[i] = 1; j->src[i] = *s;
    memcpy(*d, s->code, (size_t)s->code_len); j->src[i].code = *d; *d += (s->code_len + 7) & ~7;
    if (s->cdata) { memcpy(*d, s->cdata, s->cdata_size); j->src[i].cdata = *d; *d += (s->cdata_size + 7) & ~7u; }
}
/* g_sh_lock held: queues the pipeline of this pair for signature i, unless the pair was already drawn, has had its three
 * predictions, or the pipeline exists. */
static void predict_pair(PairRec *pr, int i) {
    if (pr->drawn || pr->npred >= 3 || (pr->sigs >> i & 1)) return;
    PKey k = g_sig[i].k;
    k.vs = pr->vs->id; k.fs = pr->fs ? pr->fs->id : 0; k.sshade = pr->fs ? pr->sshade : 0;
    uint64_t h = fnv(0xcbf29ce484222325ULL, &k, sizeof k);
    pr->sigs |= 1ull << i;
    if (pipe_find(&k, h)) return;
    pr->npred++;
    Job *j = calloc(1, sizeof *j);
    j->kind = 1; j->pipe = pipe_new(&k, pr->vs, pr->fs, h, 0); j->pipe->predicted = 1;
    g_pred_made++;
    job_push(j);
}
/* Render thread, at a draw: the pipeline of the key; made here, or waited for, when it is not ready (the frame is late). */
static Pipe *pipe_get(const PKey *k, VStage *vs, VStage *fs) {
    uint64_t h = fnv(0xcbf29ce484222325ULL, k, sizeof *k);
    int mine = 0, waited = 0;
    LONG64 t0 = 0;
    EnterCriticalSection(&g_sh_lock);
    Pipe *p = pipe_find(k, h);
    int was_queued = 0;
    if (skip_active() && !(p && p->state == 2)) {  /* shader_wait = skip: a pipeline that is not there is made by a worker; ready stage libraries are linked here (microseconds) */
        int libs_ready = D.has_gpl && gpl_sep() && !k->sshade && (fs ? vs->lib_state == 2 && fs->lib_state == 2 : vs->lib2_state == 2);
        if (!(libs_ready && (!p || p->state == 0))) {
            if (!p) { Job *j = calloc(1, sizeof *j); j->kind = 1; j->pipe = pipe_new(k, vs, fs, h, 0); job_push_front(j); }
            LeaveCriticalSection(&g_sh_lock);
            skip_note(1, vs->hb, fs ? fs->hb : 0);
            return NULL;
        }
    }
    if (!p) { p = pipe_new(k, vs, fs, h, 1); mine = 1; }
    else if (p->state == 0) { p->state = 1; mine = 1; was_queued = 1; }          /* queued, no worker has begun: made here rather than waited for behind the queue */
    else if (p->state == 1) { waited = 1; t0 = tk(); while (p->state < 2) WD_SLEEP(&g_sh_cv, &g_sh_lock, INFINITE); }
    if (!p->used) {
        int idx, i = sig_note(k, &idx);
        PairRec *pr0 = pair_get(vs, fs);
        pr0->drawn = 1;
        if (idx >= 0) { pr0->used |= 1ull << idx; cont_learn(pr0); }
        if (i >= 0) g_fu_fr_newsig++;
        if (D.has_gpl && !gpl_sep() && fs && fs->fragonly) gpl_shared_vs(vs);
        if (i >= 0 && g_predict) for (PairRec *pr = g_pair_all; pr; pr = pr->all) predict_pair(pr, i);      /* a pass signature never seen: the pairs not yet drawn get it now, on the workers */
    }
    LeaveCriticalSection(&g_sh_lock);
    if (waited) {
        LONG64 dt = tk() - t0; hold_note(H_PIPE_WAIT, dt); g_tm[5] += dt;
        pipe_hot_note(p);
        /* session 11: the line session 10 lacked (its "0 holds in fight frames" could not see these) */
        if (holdlog_on()) { LARGE_INTEGER fq; QueryPerformanceFrequency(&fq); printf("nvn_vk_hold: frame %lld (%s): PIPELINE waited for (a worker was making it), %.2f ms: vertex code %016llx (key %x %x %x %x, forced outputs %x), fragment code %016llx, topology class %d, %d colour (format %d), depth %d; made %s\n",
                                 (long long)nvn_front_frame_next(), g_in_fight ? "fight" : "no fight", (double)dt * 1000.0 / (double)fq.QuadPart, (unsigned long long)vs->hb, vs->key[0], vs->key[1], vs->key[2], vs->key[3], vs->fo, (unsigned long long)(fs ? fs->hb : 0),
                                 k->topo_class, k->ncolor, k->cfmt[0], k->dfmt, !D.has_gpl ? "whole (no libraries)" : p->lib_how == 0 ? "by a link of ready stage libraries" : "with a library compiled for it"); }
    }
    if (mine) {
        t0 = tk();
        g_render_tid = GetCurrentThreadId();
        double ms = pipe_build(p);
        LONG64 dt = tk() - t0;
        g_tm[5] += dt;
        if (!(D.has_gpl && p->lib_how == 0)) { hold_note(H_PIPE_DRAW, dt); g_pipe_miss++; pipe_hot_note(p); }      /* session 9: a link of ready libraries is not a hold (counted on its own: "linked at a draw") */
        if (holdlog_on() && !(D.has_gpl && p->lib_how == 0)) printf("nvn_vk_hold: frame %lld (%s): PIPELINE made at the draw, %.2f ms: vertex code %016llx (variant key %x %x %x %x, forced outputs %x), fragment code %016llx, topology class %d, %d colour (format %d), depth %d, samples %d; it was %s\n",
                                 (long long)nvn_front_frame_next(), g_in_fight ? "fight" : "no fight", ms, (unsigned long long)vs->hb, vs->key[0], vs->key[1], vs->key[2], vs->key[3], vs->fo, (unsigned long long)(fs ? fs->hb : 0),
                                 k->topo_class, k->ncolor, k->cfmt[0], k->dfmt, k->samples, was_queued ? "queued for a worker that had not begun" : "not known to anyone (no record, no prediction)");
        if (D.debug) printf("nvn_vk: pipeline made at a draw (%lld): stages %u/%u, class %d, %d colour (format %d), depth %d, samples %d: %.1f ms\n", (long long)g_pipe_miss, k->vs, k->fs, k->topo_class, k->ncolor, k->cfmt[0], k->dfmt, k->samples, ms);
    }
    if (!p->used) {
        p->used = 1;
        g_fu_fr_n++; if (mine) { if (D.has_gpl && p->lib_how == 0) g_fu_fr_linked++; else g_fu_fr_made++; g_fu_fr_tk += tk() - t0; } if (waited) g_fu_fr_made++;      /* round 16, SSBU_VK_FIRSTLOG: first draws of a pipeline (pair + pass signature) per frame */
        if (p->predicted && !mine) g_pred_used++;
        if (!p->recorded) { piperec_append(k, vs, fs, 0); p->recorded = 1; }
    }
    return p;
}
/* Any thread: the compute pipeline of a stage. Returns 1 when this call made it, 2 when it waited for another thread, 0 when it was there. */
static int compute_pipe_ensure(VStage *v) {
    int how = 0;
    if (v->cp_state == 2) return 0;
    EnterCriticalSection(&g_sh_lock);
    if (v->cp_state == 0) { v->cp_state = 1; how = 1; }
    else if (v->cp_state == 1) { how = 2; while (v->cp_state < 2) WD_SLEEP(&g_sh_cv, &g_sh_lock, INFINITE); }
    LeaveCriticalSection(&g_sh_lock);
    if (how == 1) {
        compute_pipe_make(v);
        EnterCriticalSection(&g_sh_lock);
        v->cp_state = 2;
        WakeAllConditionVariable(&g_sh_cv);
        LeaveCriticalSection(&g_sh_lock);
    }
    return how;
}

/* ---------------------------------------------------------------- the workers */
static HANDLE g_pw_thread[16], g_pw_gate;
/* Session 10: the render thread is about to wait for something a worker is making, and that worker may be a preparation
 * job at the lowest priority: every worker back to normal priority (each sets its own again at its next job). */
static int g_pw_nthread;
static void workers_boost(void) {
    if (g_offline || !rt_side()) return;
    for (int i = 0; i < g_pw_nthread; i++) if (g_pw_thread[i]) SetThreadPriority(g_pw_thread[i], THREAD_PRIORITY_NORMAL);
    g_boosts++;
}
static int g_pw_nthread, g_pw_n, g_pw_waited;
static int g_pw_play = 1 << 30;                      /* 2026-12-10: workers that stay after the start-up list (the others end) */
typedef struct { uint32_t magic, compute; uint64_t vs_h, fs_h; PKey k; } PipeRecIn;
static PipeRec *g_pw_rec;
static volatile LONG g_pw_next, g_pw_left;
static LONG64 g_pw_t0, g_pw_t1;
static char g_pcache_path[160];
/* PR #33. A variant named by pipes.bin, from its record: any history worker, NO lock on entry. Before, all of it (stage
 * record, SPIR-V file, vkCreateShaderModule) ran under g_sh_lock: the history workers loaded one stage at a time, and every
 * other user of the lock (the game's main thread in nvnProgramSetShaders, nvn_vk_container_seen, the look-ahead) waited
 * behind the file reads of a cold start. Now the lock is taken only to look the variant up, to register its load
 * (g_pw_loads: one load per stage and variant hash; a second history worker that wants it waits for the first on
 * g_pw_load_cv, not on g_sh_cv, whose waiters are not woken for it) and to publish it. A load that fails (record or SPIR-V
 * file missing or damaged) is remembered as NULL and published nowhere: the game's own path makes the stage when it hands
 * the program over, as before, and the bad file is read once per start instead of once per pipes.bin entry.
 * When the lock is taken again, the game's own path (a phase-2 job of a worker that has already left the history) may have
 * made the same variant meanwhile, or be making it: that one is used (waited for first while it is being made) and the
 * module just made is destroyed. Two VStages of one variant would key the history's pipelines to the one draws do not pick. */
typedef struct PwLoad { struct PwLoad *next; uint64_t hash; int stage, done; VStage *value; } PwLoad;
static PwLoad *g_pw_loads[4096];                   /* g_sh_lock; freed by prewarm_wait, after the gate */
static CONDITION_VARIABLE g_pw_load_cv;            /* a history load is done */
static VStage *pw_stage_find(int s, uint64_t vh) { /* g_sh_lock held: the variant, made and published (g_vh) */
    for (VStage *v = g_vh[vh & 4095]; v; v = v->next_h) if (v->h == vh && v->stage == s) return v;
    return NULL;
}
static VStage *pw_stage(int s, uint64_t vh) {
    LONG64 held = pw_lock(), w;
    VStage *v = pw_stage_find(s, vh);
    if (v) { pw_unlock(held); return v; }
    PwLoad *load;
    for (load = g_pw_loads[vh & 4095]; load; load = load->next) if (load->hash == vh && load->stage == s) break;
    if (load) {                                    /* another history worker is loading it (a waiter holds no load of its own: no cycle) */
        while (!load->done) {
            w = g_pw_profile ? tk() : 0;
            if (g_pw_profile) g_pw_profile->lock_hold += w - held;
            WD_SLEEP(&g_pw_load_cv, &g_sh_lock, INFINITE);
            held = g_pw_profile ? tk() : 0;
            if (g_pw_profile) g_pw_profile->stage_wait += held - w;
        }
        v = load->value;
        pw_unlock(held);
        return v;
    }
    load = calloc(1, sizeof *load);
    if (!load) vkd_fail("out of memory (the table of the prewarm's stage loads)");
    load->hash = vh; load->stage = s;
    load->next = g_pw_loads[vh & 4095]; g_pw_loads[vh & 4095] = load;
    pw_unlock(held);
    StageRec r;
    VkShaderModule mod = NULL;
    static int no_rec = -1;      /* 2026-11-29: the shader test switches see every stage (records skipped), as vstage_build does */
    if (no_rec < 0) no_rec = getenv("SPLAT_GLSL_DUMP") || getenv("SPLAT_NAN_PROBE") || getenv("SPLAT_GLSL_OVERRIDE") || getenv("SPLAT_GLSL_DIR") || getenv("SPLAT_GLSL_TINT");
    if (!no_rec && stage_rec_read(s, vh, &r)) mod = module_from_spv(r.spv);      /* the files and the module: without the lock */
    held = pw_lock();
    while (mod && !(v = pw_stage_find(s, vh))) {   /* not published meanwhile: is the game's own path making or holding it? */
        VStage *busy, *g = vstage_find(r.hb, s, r.code_len, r.key, r.fo, &busy);
        if (g && g->state == 2 && g->ok) { v = g; break; }      /* made, and it serves this key: used */
        if (g && g->state == 2) g = NULL;          /* made, but not translated: this one is published (as before) */
        if (!g) g = busy;
        if (!g) break;
        w = g_pw_profile ? tk() : 0;               /* being made (its key masks are not known yet): waited for, then looked at again */
        if (g_pw_profile) g_pw_profile->lock_hold += w - held;
        while (g->state < 2) WD_SLEEP(&g_sh_cv, &g_sh_lock, INFINITE);      /* vstage_build wakes g_sh_cv; its maker never waits for a history load */
        held = g_pw_profile ? tk() : 0;
        if (g_pw_profile) g_pw_profile->stage_wait += held - w;
    }
    if (!mod) v = pw_stage_find(s, vh);            /* the load failed: the game's path may have made it meanwhile */
    else if (!v) {
        v = vstage_new(r.hb, s, r.code_len, r.key, r.fo);
        vstage_from_rec(v, &r, vh, mod);
        v->next_h = g_vh[vh & 4095]; g_vh[vh & 4095] = v; v->state = 2;      /* published whole: nobody sees it in the making */
        mod = NULL;                                /* the published stage owns it */
        InterlockedIncrement64(&R.modules); InterlockedIncrement64(&g_pw_stages);
    }
    load->value = v; load->done = 1;
    WakeAllConditionVariable(&g_pw_load_cv);
    pw_unlock(held);
    if (mod) vkDestroyShaderModule(V.device, mod, NULL);      /* the game's path made this variant: ours is not needed */
    return v;
}
static void pw_loads_free(void) {                  /* prewarm_wait, after g_pw_gate: no history worker is in pw_stage any more */
    for (int i = 0; i < 4096; i++) {
        PwLoad *p = g_pw_loads[i];
        while (p) { PwLoad *next = p->next; free(p); p = next; }
        g_pw_loads[i] = NULL;
    }
}
/* A worker that is about to make a vertex stage gives the fragment stage of the same program to another worker first
 * (kind 3), so that a program created in the middle of a fight costs the longer of the two stages, not their sum. */
static void spawn_stage(const SSrc *src, const uint32_t *key) {
    Job *j = calloc(1, sizeof *j + (size_t)src->code_len + src->cdata_size + 16);
    uint8_t *d = j->data;
    j->kind = 3; memcpy(j->key1, key, 16);
    job_copy_src(j, &d, 1, src);
    EnterCriticalSection(&g_sh_lock);
    job_push_front(j);
    LeaveCriticalSection(&g_sh_lock);
}
/* ---- Session 9: pairs nobody announces. A program without a vertex stage (session 8, SSBU_VK_FRAGONLY) is drawn with the
 * vertex stage of ANOTHER program, so its pair is only known at the draw. The vertex stages used that way are few (one
 * screen-quad stage made 13 of the 26 unknown pipelines of run s8n1): every vertex stage ever drawn with such a fragment
 * stage is remembered ("shared"), and the pair library of shared vertex stage x fragment stage without a program of its own
 * is made by the workers (background queue) as soon as both are known. */
static VStage *g_fo[8192], *g_shvs[64];
static int g_nfo, g_nshvs;
static LONG64 g_gpl_cross;
/* SSBU_VK_GPL_CROSS: 0 no such pairs are made ahead; 1 (default) only where the fragment stage reads EXACTLY what the vertex
 * stage writes; 2 wherever the draw would take this vertex variant (run s9gn1: 3,906 such fragment stages x 21 shared vertex
 * stages = 37,059 libraries asked for, 17,693 compiled in 1,216 s of worker time: the workers were busy through the whole
 * fight and the run was WORSE than without libraries: 82 holds, 5.8 s). */
static int gpl_cross_mode(void) { static int m = -1; if (m < 0) m = getenv("SSBU_VK_GPL_CROSS") ? atoi(getenv("SSBU_VK_GPL_CROSS")) : 1; return m; }
static int gpl_pair_fits(const VStage *vs, const VStage *fs) {
    if (gpl_cross_mode() == 1) return !vs->fo && fs->in_attr == vs->out_attr;
    return (fs->in_attr & ~(vs->out_attr & ~vs->fo)) == vs->fo;      /* the draw takes the vertex variant whose forced outputs are exactly the fragment inputs the code does not write */
}
static void gpl_cross_push(VStage *vs, VStage *fs) {       /* g_sh_lock held */
    if (!gpl_cross_mode() || !gpl_pair_fits(vs, fs)) return;
    Job *j = calloc(1, sizeof *j);
    j->kind = 5; j->lvs = vs; j->lfs = fs;
    g_gpl_cross++;
    job_push_bg(j);
}
static void gpl_fo_made(VStage *v) {               /* a worker: the fragment stage of a program without a vertex stage is ready */
    if (!D.has_gpl) return;
    EnterCriticalSection(&g_sh_lock);
    if (!v->fragonly && g_nfo < 8192) { v->fragonly = 1; g_fo[g_nfo++] = v; for (int i = 0; i < g_nshvs; i++) gpl_cross_push(g_shvs[i], v); }
    LeaveCriticalSection(&g_sh_lock);
}
static void gpl_shared_vs(VStage *vs) {            /* g_sh_lock held, render thread: vs was drawn with a fragment stage of a program without a vertex stage */
    for (int i = 0; i < g_nshvs; i++) if (g_shvs[i] == vs) return;
    if (g_nshvs == 64) return;
    g_shvs[g_nshvs++] = vs;
    for (int i = 0; i < g_nfo; i++) gpl_cross_push(vs, g_fo[i]);
}
static void spawn_stage_fo(const SSrc *src, const uint32_t *key) {      /* as spawn_stage, marked: the stage of a program without a vertex stage */
    Job *j = calloc(1, sizeof *j + (size_t)src->code_len + src->cdata_size + 16);
    uint8_t *d = j->data;
    j->kind = 3; j->cont = -7; memcpy(j->key1, key, 16);
    job_copy_src(j, &d, 1, src);
    EnterCriticalSection(&g_sh_lock);
    job_push_front(j);
    LeaveCriticalSection(&g_sh_lock);
}
/* The barrier (session 9): a frame that is a loading screen (at most 60 draws) is not presented while the workers still have
 * a queued stage, pair library or pipeline: the game leaves its loading screen only when everything handed over is ready.
 * On by default with pipeline libraries (SSBU_VK_BARRIER=0 / =1 forces it). Time-out 20 s, logged loudly. */
static LONG64 g_bar_n, g_bar_tk, g_bar_max, g_bar_timeout;
static void m4_barrier(LONG64 frame, LONG64 draws) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("SSBU_VK_BARRIER"); on = e ? atoi(e) != 0 : 0; }      /* Splat2nRecomp: off by default (it held loading frames to ~5 fps) */
    if (!on || draws > 60 || !g_pw_nthread) return;
    int save = 0;
    EnterCriticalSection(&g_sh_lock);
    if (g_jq_queued != g_jq_done || g_bq_queued != g_bq_done) {
        LONG64 t0 = tk();
        LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
        /* session 10: a loading screen that waits for the workers anyway (after the boot: frame 300 on) also waits for the
         * part of the preparation that is made into memory (the largest container: the one a fight hands over at "GO"), and
         * while it waits that part has every worker at normal priority */
        int keep = frame >= 300 && g_pk_queued != g_pk_done;
        if (keep) { g_prep_urgent = 1; g_bar_keep_n++; WakeAllConditionVariable(&g_jq_cv); }
        LONG64 d0 = g_jq_done + g_bq_done, tlast = t0;
        while ((g_jq_queued != g_jq_done || g_bq_queued != g_bq_done || (keep && g_pk_queued != g_pk_done)) && tk() - t0 < 20 * fq.QuadPart) {
            WD_SLEEP(&g_sh_cv, &g_sh_lock, 20);
            if (tk() - t0 > fq.QuadPart * 15 / 100 && tk() - tlast > fq.QuadPart / 10) {      /* session 11: held longer than 150 ms: the same picture again, with the progress bar, ten times a second */
                LONG64 tot = g_jq_queued + g_bq_queued - d0, dn = g_jq_done + g_bq_done - d0;
                tlast = tk();
                LeaveCriticalSection(&g_sh_lock);
                present_progress(tot > 0 ? (float)dn / (float)tot : 0.0f);
                EnterCriticalSection(&g_sh_lock);
            }
        }
        g_prep_urgent = 0;
        LONG64 dt = tk() - t0;
        if (keep) { g_bar_keep_tk += dt; printf("nvn_vk_barrier: frame %lld: the loading screen also waited for the preparation's containers kept in memory (%.0f ms in all for this frame)\n", (long long)frame, (double)dt * 1000.0 / (double)fq.QuadPart); }
        g_bar_n++; g_bar_tk += dt; if (dt > g_bar_max) g_bar_max = dt;
        if (g_jq_queued != g_jq_done || g_bq_queued != g_bq_done) { g_bar_timeout++; printf("nvn_vk_barrier: TIME-OUT at frame %lld: after 20 s the workers still have %lld + %lld jobs: the frame is presented, pipelines may be made at a draw\n", (long long)frame, (long long)(g_jq_queued - g_jq_done), (long long)(g_bq_queued - g_bq_done)); }
        else if (dt * 10 > fq.QuadPart) printf("nvn_vk_barrier: frame %lld (a loading screen: %lld draws) was held %.0f ms until the workers had finished every queued stage and pipeline\n", (long long)frame, (long long)draws, (double)dt * 1000.0 / (double)fq.QuadPart);
        save = g_pcsave_want && frame >= 300 && !fight_recent();
    }
    LeaveCriticalSection(&g_sh_lock);
    /* session 12: the one place where the live pipeline cache is read out while the game runs: this thread, in a loading screen it holds anyway */
    if (save && InterlockedExchange(&g_pcsave_want, 0)) pcache_save_at(1, 1);
}
/* Session 7. The variants of one code that only a draw decides (integer vertex attributes, integer textures, vertex outputs
 * forced by the fragment stage of the draw) are listed in the code's .var file by the run that first needed them. Here,
 * when the program is handed over (loading), each listed variant is made from its record, so the draw finds it. */
static void variants_known(const SSrc *src, uint64_t hb) {
    char path[300];
    VarRec e[32];
    int n, how;
    snprintf(path, sizeof path, "%s/stage/%d_%016llx.var", vkc_dir(), src->stage, (unsigned long long)hb);
    FILE *fp = fopen(path, "rb");
    if (!fp) return;
    n = (int)fread(e, sizeof e[0], 32, fp);
    fclose(fp);
    for (int i = 0; i < n; i++) {
        if (e[i].magic != STAGEREC_MAGIC || !(e[i].key[0] | e[i].key[1] | e[i].key[2] | e[i].key[3] | e[i].fo)) continue;
        stage_ensure(src, hb, e[i].key, e[i].fo, &how);
        if (how == 1) { InterlockedIncrement64(&g_w_stages); InterlockedIncrement64(&g_var_known); }
    }
}
static int g_pix_ready;
static LONG64 g_pix_ambiguous;
#define PREP_MAX_FILES 4096                        /* container files of the preparation (Splat2nRecomp 2026-12-06: Splatoon 2 has 3113, one per model archive; SSBU had 393) */
static __declspec(thread) int t_walk_f = -1;       /* the container file being walked on this thread (-1: none) */
static uint8_t g_pix_announced[PREP_MAX_FILES];
static int pix_find(uint64_t hb, int *files);
static void pix_announce(int f, int why);
static void job_prog(Job *j) {
    static const uint32_t zero[4];
    int how;
    InterlockedIncrement64(&g_w_progs);
    if (!j->prep && g_pix_ready) {                 /* session 10: a program of a container of the game's data: the whole container is announced */
        uint64_t hk[3] = {0, 0, 0};
        int files[4], nf;
        for (int i = 0; i < 3; i++) if (j->has[i]) hk[i] = ssrc_hb(&j->src[i]);
        nf = pix_find(fnv(0xcbf29ce484222325ULL, hk, sizeof hk), files);
        /* only a variation that ONE file holds names its container (run s10n4: 6,693 of 24,042 index entries are variations
         * several files hold; announcing each holder made the title screen wait 15 s for 4,800 variations of containers nobody had loaded) */
        if (nf == 1 && !g_pix_announced[files[0]]) pix_announce(files[0], 1);
        else if (nf > 1) InterlockedIncrement64(&g_pix_ambiguous);
    }
    if (j->has[0] && j->has[1] && !j->prep) spawn_stage(&j->src[1], zero);      /* the preparation puts nothing on the foreground queue */
    if (j->has[2]) {
        VStage *c = stage_ensure(&j->src[2], ssrc_hb(&j->src[2]), zero, 0, &how);
        if (how == 1) InterlockedIncrement64(&g_w_stages);
        if (!g_offline && c->ok && !c->images && c->nsmp <= 32) compute_pipe_ensure(c);
    }
    if (!j->has[0]) return;
    uint64_t hv = ssrc_hb(&j->src[0]);
    VStage *vs = stage_ensure(&j->src[0], hv, zero, 0, &how), *fs = NULL;
    if (how == 1) InterlockedIncrement64(&g_w_stages);
    if (j->has[1]) { fs = stage_ensure(&j->src[1], ssrc_hb(&j->src[1]), zero, 0, &how); if (how == 1) InterlockedIncrement64(&g_w_stages); }
    if (!vs->ok || (fs && !fs->ok)) return;
    variants_known(&j->src[0], hv);                /* session 7: what earlier runs needed of this code at a draw */
    if (fs) variants_known(&j->src[1], fs->hb);
    if (fs && (fs->in_attr & ~vs->out_attr)) {    /* fragment inputs the vertex code never writes: the variant that declares them */
        vs = stage_ensure(&j->src[0], hv, zero, fs->in_attr & ~vs->out_attr, &how);
        if (how == 1) InterlockedIncrement64(&g_w_stages);
        if (!vs->ok) return;
    }
    if (j->cont) {                                 /* found by the container scan: the pair belongs to that container */
        EnterCriticalSection(&g_sh_lock);
        PairRec *pc = pair_get(vs, fs);
        if (!pc->cont) { pc->cont = (int16_t)j->cont; g_cs_pairs++; }
        cont_learn(pc);
        LeaveCriticalSection(&g_sh_lock);
    }
    if (D.has_gpl && !g_offline && gpl_sep() && !(fs && j->sshade) && stage_fits_universal(vs) && (!fs || stage_fits_universal(fs))) { int lh; stagelib_ensure(vs, 0, &lh); if (fs) stagelib_ensure(fs, 0, &lh); else stagelib_ensure(vs, 1, &lh); }      /* SSBU_VK_GPL=2: a library per stage (a program without a fragment stage: both forms of its vertex stage) */
    else
    if (D.has_gpl && !g_offline && !j->prep) { int lh; pairlib_ensure(vs, fs, 1, fs ? j->sshade : 0, &lh); }      /* session 9: the pair's shaders compiled now, without pass formats; a draw links */
    if (!g_predict || j->prep) return;
    EnterCriticalSection(&g_sh_lock);
    PairRec *pr = pair_get(vs, fs);
    pr->sshade = (uint8_t)j->sshade;
    for (int n = 0; n < 3 && !pr->drawn; n++) {    /* the three signatures most used so far */
        int best = -1;
        for (int i = 0; i < g_nsig; i++) if (!(pr->sigs >> i & 1) && (best < 0 || g_sig[i].uses > g_sig[best].uses)) best = i;
        if (best < 0) break;
        predict_pair(pr, best);
    }
    LeaveCriticalSection(&g_sh_lock);
}
static void job_draw(Job *j) {                     /* a draw the look-ahead met whose stages were not all made yet */
    int how;
    VStage *fs = NULL;
    if (j->has[1]) spawn_stage(&j->src[1], j->key1);
    uint64_t hv = ssrc_hb(&j->src[0]);
    VStage *vs = stage_ensure(&j->src[0], hv, j->key0, 0, &how);
    if (how == 1) InterlockedIncrement64(&g_w_stages);
    if (j->has[1]) { fs = stage_ensure(&j->src[1], ssrc_hb(&j->src[1]), j->key1, 0, &how); if (how == 1) InterlockedIncrement64(&g_w_stages); if (!fs->ok) return; }
    if (!vs->ok) return;
    if (fs && (fs->in_attr & ~vs->out_attr)) { vs = stage_ensure(&j->src[0], hv, j->key0, fs->in_attr & ~vs->out_attr, &how); if (how == 1) InterlockedIncrement64(&g_w_stages); if (!vs->ok) return; }
    if (!D.has_eds3 || !D.has_vids) return;        /* the key holds blend state (or, V_novids, the vertex layout) the look-ahead does not follow */
    PKey k = j->k;
    k.vs = vs->id; k.fs = fs ? fs->id : 0;
    uint64_t h = fnv(0xcbf29ce484222325ULL, &k, sizeof k);
    int mine = 0;
    EnterCriticalSection(&g_sh_lock);
    Pipe *p = pipe_find(&k, h);
    if (!p) { p = pipe_new(&k, vs, fs, h, 1); mine = 1; } else if (p->state == 0) { p->state = 1; mine = 1; }
    LeaveCriticalSection(&g_sh_lock);
    if (mine) { pipe_build(p); InterlockedIncrement64(&g_w_pipes); }
}
static int cont_walk(uint64_t base, uint64_t size, int tag, int *njobs, uint64_t obase);
static LONG64 g_cs_vars, g_cs_jobs, g_cs_tk;
/* ---- Session 10: the INDEX of the game's containers (made by the preparation thread in the first seconds of a run, no
 * translation: hashing only). Every stage code of every container file -> its file; and the first 1024 bytes of each file's
 * lowest graphics code -> its file. With it a container is ANNOUNCED whole (its file read from disk, every variation queued
 * for the workers, the loading barrier waits) as soon as the game shows any sign of it: (a) it lays a pool over the code
 * (loading; nvn_front_pool_made) or (b) it hands over ONE of its programs. Unlike the container scan this does not need the
 * container's header to be found in the game's memory (run s10n2: the searches around the programs handed over in the
 * fight all failed or were given up at their time budget, and those programs came one by one, in the fight). */
typedef struct { uint64_t hb; uint16_t file; } PixEnt;
static PixEnt g_pix[1 << 18];
static uint64_t g_pix_pool[PREP_MAX_FILES], g_pix_lo;
static uint8_t g_pix_announced[PREP_MAX_FILES];
static int g_pix_cur, g_pix_ready;
static LONG64 g_pix_shared, g_cs_skipped;
static LONG64 g_pix_n, g_pix_ann_pool, g_pix_ann_prog, g_pix_ann_vars, g_pix_ann_fight, g_pix_pool_hit, g_pix_pool_miss;
static char g_prep_dir[240];
static void pix_add(uint64_t hb, int file) {       /* the preparation thread only, before g_pix_ready */
    unsigned i = (unsigned)(hb * 0x9E3779B97F4A7C15ull >> 46);
    int same = 0;
    if (!hb) return;
    for (int n = 0; n < 4096; n++, i = (i + 1) & ((1u << 18) - 1)) {      /* the same variation in several files: up to 4 of them are kept */
        if (g_pix[i].hb == hb) { if (g_pix[i].file == file || ++same >= 4) return; continue; }
        if (!g_pix[i].hb) { g_pix[i].hb = hb; g_pix[i].file = (uint16_t)file; g_pix_n++; if (same) g_pix_shared++; return; }
    }
}
static int pix_find(uint64_t hb, int *files) {     /* any thread: the container files (at most 4) that hold this variation; returns their count */
    unsigned i = (unsigned)(hb * 0x9E3779B97F4A7C15ull >> 46);
    int nf = 0;
    if (!g_pix_ready || !hb) return 0;
    for (int n = 0; n < 4096 && nf < 4; n++, i = (i + 1) & ((1u << 18) - 1)) { if (g_pix[i].hb == hb) files[nf++] = g_pix[i].file; else if (!g_pix[i].hb) break; }
    return nf;
}
typedef struct { char name[40]; uint32_t size; uint8_t layout /* a layout archive's container ("...ArchiveShader...") */, late /* its pool was laid inside a fight (this run or an earlier one) */,
                 common /* Splat2nRecomp area mode: on the first-run list (common.txt) */, done /* area mode: prepared by an earlier run (area_done.txt) */, pack /* 2 Hero Mode pack, 4 Octo Expansion pack (pack_*.txt) */; int nvar; } PrepFile;
/* Splat2nRecomp 2026-12-06, AREA MODE (SPLAT_PREP_AREA=1): the first start prepares only the containers named in the store's
 * common.txt (tools/51_bnsh_extract.py: everything that is not a model's own archive); a model's container is prepared
 * into the cache (background queue) when the game lays its pool (its loading), once per PC: area_done.txt in the cache
 * folder lists them under the preparation's marker name. Stages over SPLAT_PREP_BIG bytes (default 12288, 0 = no limit)
 * are left out of every preparation (run of 2026-12-06: 10 stages over 12 KB took 150-340 s each, half of all the time). */
static int g_area = -1, g_prep_big = -1;
static LONG64 g_prep_total, g_pdbg_bigskip, g_area_ann, g_area_skip, g_area_opens, g_area_hits;
/* 2026-12-07, the area HOLD (nvn_vk_draw.c area_hold): jobs of the area mode not done yet = announcements queued (job kind
 * 8) + the variation jobs they queued (tag -5). Raised before a job is pushed, lowered when a worker has finished it, so it
 * is never 0 while work of a loaded area is left. g_area_save_want: area mode writes the pipeline cache inside a hold. */
static volatile LONG64 g_area_pending, g_area_queued_all;
static volatile LONG g_area_save_want;
static HANDLE g_big_sem;                           /* at most big_par() giant stages compiled at a time (run of 2026-12-06: 14 GB with 6 in parallel) */
/* Splat2nRecomp 2026-12-07 (later), MODE PACKS and an HONEST PROGRESS SCREEN (user: "the loading screens often have wrong time
 * estimates, and pause on large shaders; I want to see how much of a current shader is complete").
 * - Packs (tools/52_mode_packs.py): pack_start.txt is the first-start list (common.txt's place); pack_hero.txt and
 *   pack_octo.txt are prepared all at once the first time the game opens one of pack_<mode>_triggers.txt (a level's own
 *   terrain model), behind the hold screen (nvn_vk_draw.c area_hold). Once per PC (area_done.txt).
 * - Weights: a job's cost is the sum of stage_wt() of its stages not met before in this run (driver compile time grows
 *   about with the square of the code length: 27 KB stages took 150-340 s, small ones well under a second). The screens
 *   show done weight / total weight and a time left from the measured rate, not jobs / jobs.
 * - Giant stages (over SPLAT_PREP_BIG bytes) go to a queue of their own (g_gq), taken FIRST by at most big_par() workers
 *   (SPLAT_PREP_BIG_PAR, default 3): they start at once instead of being the last minutes of a screen, and the others
 *   keep making the small ones meanwhile. Each one being made has a slot (g_bigslot): the screen shows its time so far
 *   against the time expected for its size (learned from the giants finished, an estimate: the driver reports nothing). */
static volatile LONG64 g_wt_queued, g_wt_done, g_wt_plan;
static Job *g_gq_head, *g_gq_tail;
static int g_gq_running;
static volatile LONG g_big_hold;                   /* 2026-12-08 (builder, Octo Expansion): set while the process memory is high: giants in flight finish, no new one starts */
typedef struct { volatile LONG64 hb, t0, w; volatile LONG len, on; } BigSlot;
static BigSlot g_bigslot[8];
static volatile LONG64 g_big_n, g_big_w_done, g_big_tk_done;
static volatile LONG g_pack_active, g_pack_queued[3], g_ann_left;      /* g_ann_left: announcements (kind 8) not done: the total is still growing */
static const char *volatile g_pack_title = "";
/* 2026-12-08 (E-BLD2, Multiplayer group): 4 giants of ~4 GB each started in the first second, before the memory hold
 * could act; the restart (exit 4) threw them away and the next run started the same 4: a loop. The builder now keeps a
 * back-off across restarts in cache/vk/bld_bigpar.txt (giants at once, halved at each memory restart, deleted when a
 * build FINISHES) and cache/vk/bld_bigskip.txt (giants that hit the limit running ALONE: left to their first draw). */
static int big_par(void) {
    static int n = -1;
    if (n < 0) {
        const char *e = getenv("SPLAT_PREP_BIG_PAR"); n = e ? atoi(e) : 3;
        const char *b = getenv("SPLAT_SHADER_BUILDER");
        if (b && atoi(b) > 0) { FILE *f = fopen(vkc_file("bld_bigpar.txt"), "rb"); int k = 0; if (f) { if (fscanf(f, "%d", &k) == 1 && k > 0 && k < n) n = k; fclose(f); } }
        if (n < 1) n = 1; if (n > 8) n = 8;
    }
    return n;
}
static uint64_t g_bigskip[256]; static int g_bigskip_n = -1;
static int big_skipped(uint64_t hb) {
    if (g_bigskip_n < 0) {
        int n = 0; const char *b = getenv("SPLAT_SHADER_BUILDER");
        if (b && atoi(b) > 0) { FILE *f = fopen(vkc_file("bld_bigskip.txt"), "rb"); unsigned long long h; if (f) { while (n < 256 && fscanf(f, "%llx", &h) == 1) g_bigskip[n++] = h; fclose(f); } }
        g_bigskip_n = n;
    }
    for (int i = 0; i < g_bigskip_n; i++) if (g_bigskip[i] == hb) return 1;
    return 0;
}
static LONG64 stage_wt(int len) { LONG64 k = len; return 1000 + k * k / 1048; }      /* about 1000 per KB^2, + 1000 */
static uint64_t g_wt_seen[2][1 << 18];             /* [0] the plan pass (prep thread), [1] the queued jobs (g_sh_lock held) */
static LONG64 wt_new(int set, uint64_t hb, int len, int stage) {
    if (!hb) hb = 1;
    for (unsigned i = (unsigned)(hb * 0x9E3779B97F4A7C15ull >> 46), n = 0; n < (1u << 18); i = (i + 1) & ((1u << 18) - 1), n++) {
        if (g_wt_seen[set][i] == hb) return 0;
        if (!g_wt_seen[set][i]) {
            g_wt_seen[set][i] = hb;
            /* 2026-12-07 (user: the estimate "climbed to 24 minutes, then very steeply decreasing"): a stage an earlier run
             * made has its record; it is a record read + a pipeline-cache hit (~50 ms), not a compile: nearly free */
            char path[400];
            snprintf(path, sizeof path, "%s/stage/%d_%016llx.var", vkc_dir(), stage, (unsigned long long)hb);
            return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES ? 100 : stage_wt(len);
        }
    }
    return 0;
}
static double big_secs_per_wt(void) {              /* learned from the giants finished; before two: 27 KB ~ 250 s */
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    return g_big_n >= 2 && g_big_w_done > 0 ? (double)g_big_tk_done / (double)f.QuadPart / (double)g_big_w_done : 3.4e-4;
}
static double wt_done_eff(void) {                  /* done weight + the expected share of each giant being made (at most 95 %) */
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    double d = (double)g_wt_done, k = big_secs_per_wt();
    LONG64 now = tk();
    for (int i = 0; i < 8; i++) if (g_bigslot[i].on == 1) {
        double el = (double)(now - g_bigslot[i].t0) / (double)f.QuadPart, ex = (double)g_bigslot[i].w * k, r = ex > 0 ? el / ex : 0;
        d += (double)g_bigslot[i].w * (r > 0.95 ? 0.95 : r);
    }
    return d;
}
static int area_on(void) { if (g_area < 0) g_area = getenv("SPLAT_PREP_AREA") ? atoi(getenv("SPLAT_PREP_AREA")) != 0 : 0; return g_area; }
static int prep_big(void) { if (g_prep_big < 0) g_prep_big = getenv("SPLAT_PREP_BIG") ? atoi(getenv("SPLAT_PREP_BIG")) : 12288; return g_prep_big; }
static PrepFile g_prep_file[PREP_MAX_FILES];
/* A worker: container file `f` is read and every variation goes to the background queue (the barrier and the callers of
 * nvnProgramSetShaders outside a fight wait for that queue). why: 0 a pool was laid over its code, 1 one of its programs was handed over. */
static void pix_announce(int f, int why) {
    char path[400];
    if (f < 0 || f >= PREP_MAX_FILES) return;
    EnterCriticalSection(&g_sh_lock);
    int was = g_pix_announced[f];
    g_pix_announced[f] = 1;
    LeaveCriticalSection(&g_sh_lock);
    if (was) return;
    if (area_on() && (g_prep_file[f].done || g_prep_file[f].common)) { InterlockedIncrement64(&g_area_skip); return; }      /* prepared already (an earlier run, or the first-run list) */
    snprintf(path, sizeof path, "%s/%s", g_prep_dir, g_prep_file[f].name);
    FILE *fp = fopen(path, "rb");
    if (!fp) return;
    size_t n = g_prep_file[f].size;
    uint8_t *raw = malloc(n + 128), *buf = raw ? raw + 16 : NULL;
    int nj = 0, nv = -1;
    if (buf && fread(buf, 1, n, fp) == n) { t_walk_f = f; nv = cont_walk((uint64_t)(uintptr_t)buf, (uint64_t)n, area_on() ? -5 : -4, &nj, 0); t_walk_f = -1; }
    if (area_on() && nv >= 0) {                     /* once per PC: listed now (a run closed before its jobs end leaves the rest to the draws, as before) */
        g_prep_file[f].done = 1; InterlockedIncrement64(&g_area_ann);
        EnterCriticalSection(&g_sh_lock);
        FILE *df = fopen(vkc_file("area_done.txt"), "ab");
        if (df) { fprintf(df, "%s\n", g_prep_file[f].name); fclose(df); }
        LeaveCriticalSection(&g_sh_lock);
    }
    free(raw);
    fclose(fp);
    InterlockedIncrement64(why ? &g_pix_ann_prog : &g_pix_ann_pool); InterlockedAdd64(&g_pix_ann_vars, nv > 0 ? nv : 0);
    if (g_in_fight) InterlockedIncrement64(&g_pix_ann_fight);
    if (g_in_fight && !g_prep_file[f].late) {       /* session 11: a pool laid inside a fight: remembered, so that the next start prepares this file first */
        g_prep_file[f].late = 1;
        EnterCriticalSection(&g_sh_lock);
        FILE *lf = fopen(vkc_file("late_containers.txt"), "ab");
        if (lf) { fprintf(lf, "%s\n", g_prep_file[f].name); fclose(lf); }
        LeaveCriticalSection(&g_sh_lock);
    }
    printf("nvn_vk_prep: container file %s (%u KB, %d variations) ANNOUNCED at frame %lld (%s) because %s: every variation queued for the workers\n", g_prep_file[f].name, (unsigned)(n >> 10), nv, (long long)nvn_front_frame_next(),
           g_in_fight ? "IN A FIGHT" : "no fight", why ? "the game handed over one of its programs" : "the game laid a pool over its code");
    fflush(stdout);
}
static void job_scan(Job *j) {                     /* session 7: a container met by the game's thread, walked here on its copy */
    LONG64 t0 = tk();
    int njobs = 0, nvar = cont_walk(j->cbase, j->csize, j->cont, &njobs, j->cobase);
    InterlockedAdd64(&g_cs_vars, nvar > 0 ? nvar : 0); InterlockedAdd64(&g_cs_jobs, njobs); InterlockedAdd64(&g_cs_tk, tk() - t0);
    if (nvar < 0) { printf("nvn_vk_cscan: container #%d (%llu KB, copied from %llx): NOT UNDERSTOOD (no grsc block or variation array out of the file)\n", j->cont - 1, (unsigned long long)(j->csize >> 10), (unsigned long long)j->cobase); fflush(stdout); }
    free((void *)(uintptr_t)j->cbase);
}
/* Session 10, the preparation's variation job in its normal form (prep == 2, "to the cache"): each stage is translated
 * (record + SPIR-V on disk), its library is compiled (into the driver's pipeline cache) and BOTH are destroyed again: nothing
 * stays in memory (measured, run s10n1: 9,324 stage libraries kept = 4.5 GB more private memory on NVIDIA; the game has about
 * 25,000 stage variants). When the game later hands the container over, each stage is a record read and its library a hit
 * of the pipeline cache. A code the game has handed over itself is left to that path. Compute stages are few: made and kept. */
typedef struct { uint64_t key; uint32_t in_attr, out_attr, dep; int ok, done; } PrepSt;
/* 2026-12-08 (E056, boss / mission 4 dips): a vertex stage's version depends on the draw's vertex FORMATS (key0 of
 * nvn_vk_draw.c: attribute slot n integer, signed integer, or 10-10-10-2 snorm decoded by the shader). The preparation
 * made only the all-float version, so skinned models (bone index _i0 = integer) and packed normals (_n0) were compiled
 * at their first draw. tools/54_vertex_layouts.py reads every model file (its bfres vertex formats + its bfsha slot
 * table) and writes <store>/vertex_layouts.txt: "<container>.bnsh<TAB>1N,6I 1N ..." (slot + I uint / S sint / N snorm).
 * Each job of a container walk carries its file (Job.vlf); job_prep makes those versions too, masked by the stage's dep
 * (a stage that does not read slot 6 gets no second version). */
static uint8_t g_vl_n[PREP_MAX_FILES];
static volatile LONG64 g_vl_made;                 /* vertex layout versions asked for (made or found) */
static uint32_t g_vl[PREP_MAX_FILES][4][2];
static INIT_ONCE g_vl_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK vl_load(PINIT_ONCE o, PVOID a, PVOID *c) {
    (void)o; (void)a; (void)c;
    char path[300], ln[512];
    snprintf(path, sizeof path, "%s/vertex_layouts.txt", g_prep_dir);
    FILE *f = fopen(path, "rb");
    int nf = 0, nl = 0;
    while (f && fgets(ln, sizeof ln, f)) {
        char *tab = strchr(ln, '\t'); if (!tab) continue;
        *tab = 0;
        int fi = -1;
        for (int i = 0; i < g_prep_nfiles; i++) if (!strcmp(ln, g_prep_file[i].name)) { fi = i; break; }
        if (fi < 0) continue;
        for (char *tok = strtok(tab + 1, " \r\n"); tok && g_vl_n[fi] < 4; tok = strtok(NULL, " \r\n")) {
            uint32_t k0 = 0, k1 = 0;
            for (char *p = tok; *p; ) {
                int slot = (int)strtol(p, &p, 10); char kind = *p ? *p++ : 0;
                if (slot >= 0 && slot < 16) {
                    if (kind == 'I') k0 |= 1u << slot;
                    else if (kind == 'S') { k0 |= 1u << slot; k1 |= 1u << slot; }
                    else if (kind == 'N' && vfmt_snorm_emu()) k0 |= 1u << (16 + slot);
                }
                if (*p == ',') p++;
            }
            if (k0 || k1) { g_vl[fi][g_vl_n[fi]][0] = k0; g_vl[fi][g_vl_n[fi]][1] = k1; g_vl_n[fi]++; nl++; }
        }
        if (g_vl_n[fi]) nf++;
    }
    if (f) fclose(f);
    printf("nvn_vk_prep: vertex layouts: %d containers, %d layouts (%s)%s\n", nf, nl, path, f ? "" : ": FILE MISSING, run tools/54_vertex_layouts.py");
    fflush(stdout);
    return TRUE;
}
static int vl_file(void) { if (t_walk_f < 0) return 0; InitOnceExecuteOnce(&g_vl_once, vl_load, NULL, NULL); return g_vl_n[t_walk_f] ? t_walk_f + 1 : 0; }
static PrepSt g_prep_st[1 << 17];
static LONG64 g_prep_stages, g_prep_fromrec, g_prep_dup, g_prep_had, g_prep_libs, g_prep_tr_tk, g_prep_lib_tk;
/* Splat2nRecomp 2026-12-06: what the debug screen (nvn_vk_draw.c prep_first_hold, SPLAT_PREP_DEBUG) shows: the stage being made
 * now, the slowest so far, failures, the container file being read. Racy reads by the render thread; display only. */
static volatile LONG64 g_pdbg_busy, g_pdbg_fail, g_pdbg_last_hb, g_pdbg_last_us, g_pdbg_last_stage, g_pdbg_max_hb, g_pdbg_max_us, g_pdbg_max_stage, g_pdbg_cur_hb, g_pdbg_cur_t0;
static char g_pdbg_file[48];
static int g_pdbg_on = -1;
static int pdbg_on(void) { if (g_pdbg_on < 0) g_pdbg_on = getenv("SPLAT_PREP_DEBUG") ? atoi(getenv("SPLAT_PREP_DEBUG")) != 0 : 1; return g_pdbg_on; }
static PrepSt prep_stage(const SSrc *src, uint32_t fo, int alone, const uint32_t *vk) {      /* vk: the vertex key (E056 layouts), NULL = all-float */
    static const uint32_t zero0[4];
    const uint32_t *zero = vk ? vk : zero0;
    PrepSt r;
    uint64_t hb = ssrc_hb(src), key = fnv(fnv(vk ? fnv(hb, vk, 8) : hb, &fo, 4), &src->stage, 4) * 2 + (uint64_t)(alone != 0);
    VStage *busy = NULL, *v;
    unsigned i = (unsigned)(key * 0x9E3779B97F4A7C15ull >> 47);
    int how;
    memset(&r, 0, sizeof r);
    int big = prep_big() > 0 && src->code_len > prep_big();
    if (big && !area_on()) {      /* Splat2nRecomp: a giant stage is left to its first draw (SPLAT_PREP_BIG) in the full pass; area / pack mode makes it (2026-12-07: giant queue first, behind the hold screens) */
        LONG64 n = InterlockedIncrement64(&g_pdbg_bigskip);
        if (n <= 20 && pdbg_on()) { printf("nvn_vk_prep_dbg: stage %016llx (%d bytes) left out: over SPLAT_PREP_BIG=%d (file %s)\n", (unsigned long long)hb, (int)src->code_len, prep_big(), g_pdbg_file); fflush(stdout); }
        r.done = 1;
        return r;
    }
    if (big && big_skipped(hb)) {                  /* E-BLD2: too big for this PC's memory even alone: its first draw makes it */
        LONG64 n = InterlockedIncrement64(&g_pdbg_bigskip);
        if (n <= 20) { printf("nvn_vk_bld: large shader %016llx (%d bytes) left to its first draw (bld_bigskip.txt)\n", (unsigned long long)hb, (int)src->code_len); fflush(stdout); }
        r.done = 1;
        return r;
    }
    if (!key) key = 2;
    EnterCriticalSection(&g_sh_lock);
    v = vstage_find(hb, src->stage, src->code_len, zero, fo, &busy);
    if (!v && !busy) {
        for (;; i = (i + 1) & ((1u << 17) - 1)) {
            if (g_prep_st[i].key == key) { while (!g_prep_st[i].done) WD_SLEEP(&g_sh_cv, &g_sh_lock, INFINITE); r = g_prep_st[i]; g_prep_dup++; LeaveCriticalSection(&g_sh_lock); return r; }
            if (!g_prep_st[i].key) { g_prep_st[i].key = key; break; }
        }
    }
    LeaveCriticalSection(&g_sh_lock);
    if (v || busy) {                               /* the game handed this code over itself */
        v = stage_ensure(src, hb, zero, fo, &how);
        r.ok = v->ok; r.in_attr = v->in_attr; r.out_attr = v->out_attr; r.dep = v->dep; r.done = 1;
        InterlockedIncrement64(&g_prep_had);
        return r;
    }
    if (big) {                                     /* at most 2 giants at a time (memory) */
        if (!g_big_sem) { HANDLE s = CreateSemaphoreA(NULL, big_par(), big_par(), NULL); if (InterlockedCompareExchangePointer((PVOID *)&g_big_sem, s, NULL)) CloseHandle(s); }
        WaitForSingleObject(g_big_sem, INFINITE);
    }
    int slot = -1;
    if (big) for (int k = 0; k < 8 && slot < 0; k++) if (InterlockedCompareExchange(&g_bigslot[k].on, 2, 0) == 0) slot = k;      /* 2: being filled */
    if (slot >= 0) { g_bigslot[slot].hb = (LONG64)hb; g_bigslot[slot].len = src->code_len; g_bigslot[slot].w = stage_wt(src->code_len); g_bigslot[slot].t0 = tk(); g_bigslot[slot].on = 1; }
    VStage *t = calloc(1, sizeof *t);
    LONG64 t0 = tk();
    InterlockedIncrement64(&g_pdbg_busy); g_pdbg_cur_hb = (LONG64)hb; g_pdbg_cur_t0 = t0;
    t->hb = hb; t->stage = src->stage; t->code_len = src->code_len; t->fo = fo; t->state = 1; t->temp = 1; memcpy(t->key, zero, 16);
    vstage_build(t, src);
    LONG64 t1 = tk();
    InterlockedIncrement64(&g_prep_stages); if (t->from_rec) InterlockedIncrement64(&g_prep_fromrec);
    InterlockedAdd64(&g_prep_tr_tk, t1 - t0);
    if (t->ok && D.has_gpl && gpl_sep() && stage_fits_universal(t)) {
        int lh;
        stagelib_ensure(t, 0, &lh); InterlockedIncrement64(&g_prep_libs);
        if (alone) { stagelib_ensure(t, 1, &lh); InterlockedIncrement64(&g_prep_libs); }
        InterlockedAdd64(&g_prep_lib_tk, tk() - t1);
    }
    {   static LONG64 qf; if (!qf) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); qf = f.QuadPart; }
        LONG64 us = (tk() - t0) * 1000000 / qf;
        if (!t->ok) InterlockedIncrement64(&g_pdbg_fail);
        g_pdbg_last_hb = (LONG64)hb; g_pdbg_last_us = us; g_pdbg_last_stage = src->stage;
        if (us > g_pdbg_max_us) { g_pdbg_max_us = us; g_pdbg_max_hb = (LONG64)hb; g_pdbg_max_stage = src->stage; }
        if (pdbg_on() && us > 2000000) { printf("nvn_vk_prep_dbg: SLOW stage %016llx (%s, %u bytes) took %.1f s (%s, file %s)\n", (unsigned long long)hb, src->stage == 1 ? "fragment" : src->stage == 0 ? "vertex" : "other", (unsigned)src->code_len, (double)us / 1e6, t->ok ? "ok" : "FAILED", g_pdbg_file); fflush(stdout); }
        InterlockedDecrement64(&g_pdbg_busy);
    }
    if (slot >= 0) {                               /* the time per weight of the giants, for the next ones' estimate */
        InterlockedIncrement64(&g_big_n); InterlockedAdd64(&g_big_w_done, g_bigslot[slot].w); InterlockedAdd64(&g_big_tk_done, tk() - g_bigslot[slot].t0);
        g_bigslot[slot].on = 0;
    }
    if (big) ReleaseSemaphore(g_big_sem, 1, NULL);
    if (t->lib) vkDestroyPipeline(V.device, t->lib, NULL);
    if (t->lib2) vkDestroyPipeline(V.device, t->lib2, NULL);
    if (t->mod) vkDestroyShaderModule(V.device, t->mod, NULL);
    r.key = key; r.ok = t->ok; r.in_attr = t->in_attr; r.out_attr = t->out_attr; r.dep = t->dep; r.done = 1;
    free(t);
    EnterCriticalSection(&g_sh_lock);
    g_prep_st[i] = r;
    WakeAllConditionVariable(&g_sh_cv);
    LeaveCriticalSection(&g_sh_lock);
    return r;
}
static void job_prep(Job *j) {
    static const uint32_t zero[4];
    if (j->has[2]) {
        int how;
        VStage *c = stage_ensure(&j->src[2], ssrc_hb(&j->src[2]), zero, 0, &how);
        if (c->ok && !c->images && c->nsmp <= 32) compute_pipe_ensure(c);
    }
    if (!j->has[0]) return;
    PrepSt vs = prep_stage(&j->src[0], 0, !j->has[1], NULL), fs;
    memset(&fs, 0, sizeof fs);
    if (j->has[1]) fs = prep_stage(&j->src[1], 0, 0, NULL);
    if (vs.ok && fs.ok && (fs.in_attr & ~vs.out_attr)) prep_stage(&j->src[0], fs.in_attr & ~vs.out_attr, 0, NULL);      /* fragment inputs the vertex code never writes: the variant that declares them */
    if (vs.ok && vs.dep && j->vlf > 0 && j->vlf <= PREP_MAX_FILES) {      /* E056: the versions for this model's vertex layouts */
        int f = j->vlf - 1, nd = 0;
        uint32_t done[4][2];
        for (int l = 0; l < g_vl_n[f]; l++) {
            uint32_t k[4] = {g_vl[f][l][0] & vs.dep, g_vl[f][l][1] & vs.dep & 0xFFFFu, 0, 0};      /* dep holds bits 16+ (snorm-decoded slots) itself */
            if (!k[0] && !k[1]) continue;          /* the stage reads none of these slots: the all-float version serves it */
            int dup = 0;
            for (int d = 0; d < nd; d++) if (done[d][0] == k[0] && done[d][1] == k[1]) dup = 1;
            if (dup) continue;
            done[nd][0] = k[0]; done[nd][1] = k[1]; nd++;
            PrepSt v2 = prep_stage(&j->src[0], 0, !j->has[1], k);
            InterlockedIncrement64(&g_vl_made);
            if (v2.ok && fs.ok && (fs.in_attr & ~v2.out_attr)) prep_stage(&j->src[0], fs.in_attr & ~v2.out_attr, 0, k);
        }
    }
}
static int g_pw_nhot;                              /* 2026-12-09: the first g_pw_nhot entries of g_pw_rec are hot (pipes_hot.bin) */
static volatile LONG g_pw_hot_left;
static HANDLE g_pw_hot_gate;
static void pw_hot_done(LONG i) { if (i < g_pw_nhot && InterlockedDecrement(&g_pw_hot_left) == 0 && g_pw_hot_gate) SetEvent(g_pw_hot_gate); }
static DWORD WINAPI pw_main(void *arg) {           /* arg: the worker's number (its SSBU_VK_PREWARM_PROFILE record) */
    g_pw_profile = g_pw_profile_on ? &g_pw_profiles[(uintptr_t)arg & 15] : NULL;
    for (;;) {                                     /* 1. the keys of earlier runs */
        LONG i = InterlockedIncrement(&g_pw_next) - 1;
        if (i >= g_pw_n) break;
        PipeRec *r = &g_pw_rec[i];
        VStage *vs = pw_stage(r->compute ? 5 : 0, r->vs_h), *fs = r->fs_h ? pw_stage(1, r->fs_h) : NULL;      /* PR #33: each takes g_sh_lock itself, not across its files */
        LONG64 held = pw_lock();
        Pipe *p = NULL;
        if (vs && !r->compute && (!r->fs_h || fs)) {
            r->k.vs = vs->id; r->k.fs = fs ? fs->id : 0;
            uint64_t h = fnv(0xcbf29ce484222325ULL, &r->k, sizeof r->k);
            if (!pipe_find(&r->k, h)) { p = pipe_new(&r->k, vs, fs, h, 1); p->recorded = 1; }
            int idx;
            sig_note(&r->k, &idx);
            PairRec *pr0 = pair_get(vs, fs);
            pr0->drawn = 1;                        /* a pair with recorded keys needs no prediction */
            if (idx >= 0) pr0->used |= 1ull << idx;
        }
        pw_unlock(held);
        if (!vs || (r->fs_h && !fs)) { InterlockedIncrement64(&g_pw_failed); pw_hot_done(i); continue; }      /* a stage record or SPIR-V file is gone: made when the game hands the program over, as on a first run */
        if (r->compute) { vs->cp_recorded = 1; if (compute_pipe_ensure(vs) == 1) InterlockedIncrement64(&g_pw_pipes); pw_hot_done(i); continue; }
        if (p) { pipe_build(p); InterlockedIncrement64(&g_pw_pipes); }
        pw_hot_done(i);
    }
    g_pw_profile = NULL;                           /* phase 2 is not measured */
    InterlockedExchange64(&g_pw_t1, tk());
    if (InterlockedDecrement(&g_pw_left) == 0) SetEvent(g_pw_gate);
    if ((int)(uintptr_t)arg >= g_pw_play) return 0;  /* a start-up-only worker (see g_pw_play) */
    int prio = THREAD_PRIORITY_NORMAL;
    for (;;) {                                     /* 2. what the game hands over while it runs */
        while (g_bld_pause && !g_m4_quit) Sleep(100);      /* 2026-12-08: the shader builder paused (its menu): no new job; one being made finishes */
        {   /* Session 7: in a fight the workers run BELOW the game's threads (measured, run s7fn1 frames 2101-2118: the 16
             * workers making the container scan's pipelines kept the CPU 80% busy and the main thread's frames took 32-40 ms).
             * SSBU_VK_WORKER_PRIO=0 keeps them at normal priority. */
            static int on = -1;
            if (on < 0) on = !(getenv("SSBU_VK_WORKER_PRIO") && !atoi(getenv("SSBU_VK_WORKER_PRIO")));
            int want = on && g_in_fight ? THREAD_PRIORITY_BELOW_NORMAL : THREAD_PRIORITY_NORMAL;
            if (want != prio) { SetThreadPriority(GetCurrentThread(), want); prio = want; }
        }
        EnterCriticalSection(&g_sh_lock);
        /* session 10: a preparation job may be taken when nothing else waits; in a fight by at most g_prep_fight_cap workers */
#define PQ_OK (g_pq_head && g_pq_running < (g_prep_urgent ? 64 : fight_recent() ? g_prep_fight_cap : g_prep_cap))
#define GQ_OK (g_gq_head && g_gq_running < big_par() && (!g_big_hold || !g_gq_running))      /* 2026-12-08: memory hold = no new giant while one runs */
        while (!g_jq_head && !GQ_OK && !g_bq_head && !PQ_OK && !g_m4_quit) SleepConditionVariableCS(&g_jq_cv, &g_sh_lock, g_pq_head || g_gq_head ? 50 : INFINITE);
        Job *j = g_jq_head;
        int bg = 0;
        if (j) { g_jq_head = j->next; if (!g_jq_head) g_jq_tail = NULL; }
        else if (!g_m4_quit && GQ_OK) { j = g_gq_head; g_gq_head = j->next; if (!g_gq_head) g_gq_tail = NULL; bg = j->gfrom; g_gq_running++; if (bg == 2) g_pq_running++; }      /* Splat2nRecomp: a giant first (its own cap) */
        else if (!g_m4_quit && (j = g_bq_head) != NULL) { g_bq_head = j->next; if (!g_bq_head) g_bq_tail = NULL; bg = 1; }      /* at exit the background work is left undone */
        else if (!g_m4_quit && PQ_OK) { j = g_pq_head; g_pq_head = j->next; if (!g_pq_head) g_pq_tail = NULL; bg = 2; g_pq_running++; }
        Pipe *p = NULL;
        if (j && j->kind == 1 && j->pipe->state == 0) { p = j->pipe; p->state = 1; }
        LeaveCriticalSection(&g_sh_lock);
        if (!j) break;
        if (bg == 2) {                             /* the preparation runs BELOW everything of the game: below normal in menus, lowest in a fight */
            int want = g_prep_urgent ? THREAD_PRIORITY_NORMAL : g_in_fight ? THREAD_PRIORITY_LOWEST : THREAD_PRIORITY_BELOW_NORMAL;
            SetThreadPriority(GetCurrentThread(), want); prio = -99;      /* set again at the next job (workers_boost may have changed it meanwhile) */
        }
        if (j->kind == 0) { if (j->prep == 2) job_prep(j); else job_prog(j); }
        else if (j->kind == 2) job_draw(j);
        else if (j->kind == 3) { int how; VStage *v = stage_ensure(&j->src[1], ssrc_hb(&j->src[1]), j->key1, 0, &how); if (how == 1) InterlockedIncrement64(&g_w_stages); if (v && v->ok && D.has_gpl && gpl_sep() && !g_offline && stage_fits_universal(v)) { int lh; stagelib_ensure(v, 0, &lh); } else if (j->cont == -7 && v && v->ok) gpl_fo_made(v); }
        else if (j->kind == 5) { int lh; pairlib_ensure(j->lvs, j->lfs, 1, 0, &lh); }
        else if (j->kind == 6) gpl_optimise(j->pipe);
        else if (j->kind == 7) { int how, lh; VStage *v = stage_ensure(&j->src[1], ssrc_hb(&j->src[1]), j->key1, (uint32_t)j->sshade, &how); if (how == 1) InterlockedIncrement64(&g_w_stages); if (v && v->ok && D.has_gpl && gpl_sep() && stage_fits_universal(v)) stagelib_ensure(v, 0, &lh); }      /* the stage a skipped draw waits for */
        else if (j->kind == 4) job_scan(j);
        else if (j->kind == 8) pix_announce(j->cont, 0);
        else if (p) { pipe_build(p); InterlockedIncrement64(&g_w_pipes); }
        int pk = j->prep == 1, area = j->kind == 8 ? area_on() : bg == 1 && j->kind == 0 && j->prep == 2;      /* area mode's work (kind 8 from area_queue; tag -5 variation jobs) */
        LONG64 jwt = j->wt; int jg = j->gfrom, jann = j->kind == 8 && area_on(), jbf = j->bfile;
        free(j);
        if (jbf) bld_job_done(jbf, jwt, jg);
        if (jann) InterlockedDecrement(&g_ann_left);
        if (jwt) InterlockedAdd64(&g_wt_done, jwt);
        if (area) InterlockedDecrement64(&g_area_pending);
        EnterCriticalSection(&g_sh_lock);
        if (jg) g_gq_running--;
        if (bg == 2) { g_pq_done++; g_pq_running--; if (pk) g_pk_done++; } else if (bg) g_bq_done++; else g_jq_done++;
        WakeAllConditionVariable(&g_sh_cv);
        LeaveCriticalSection(&g_sh_lock);
    }
    return 0;
}
/* nvnProgramSetShaders, GUEST thread (called by the front end when the renderer is Vulkan): the program's stages go to
 * the workers now. The caller is held only while more jobs wait than there are workers (a burst of a loading thread),
 * so that loading ends when its shaders are ready; a single program created during a fight does not hold its caller. */
/* Session 7 (SSBU_VK_STAGECOPY=1; OFF by default until it has a whole verification). Measured in a first run (s7gn1, hold
 * log): 32 of the 34 stages made or waited for at a draw had a code hash that NOBODY had handed over, although their programs
 * were set long before: Stage.code points into the GAME's memory and that memory no longer held at the draw what it held at
 * nvnProgramSetShaders (a console's driver compiles at that call and never reads the memory again). With the switch the
 * stage's bytes (program header, code, constant-buffer-1 data, in their relative places) are copied at the call and the
 * stage points at the copy; the copy of an earlier call for the same stage is freed. */
static struct { Stage *st; void *blk; } g_scopy[65536];
static LONG64 g_scopy_n, g_scopy_bytes;
static void stage_copy(Stage *st, int s) {
    if (!st->code || st->code_len <= 0) return;
    const uint8_t *lo = st->code - (s == 5 ? 0 : 0x30), *hi = st->code + st->code_len;
    if (st->ctl[3] && st->ctl[4] && lo + st->ctl[4] + st->ctl[3] > hi) hi = lo + st->ctl[4] + st->ctl[3];
    size_t n = (size_t)(hi - lo);
    if (n > (16u << 20)) return;
    unsigned i = (unsigned)(((uintptr_t)st * 0x9E3779B97F4A7C15ull) >> 48);
    int k;
    for (k = 0; k < 64; k++, i = (i + 1) & 65535) if (g_scopy[i].st == st || !g_scopy[i].st) break;
    if (k == 64) return;                           /* table neighbourhood full: the stage keeps pointing at the game's memory */
    if (g_scopy[i].st == st && st->code >= (const uint8_t *)g_scopy[i].blk && st->code < (const uint8_t *)g_scopy[i].blk + (16u << 20) && lo == (const uint8_t *)g_scopy[i].blk) return;      /* already the copy */
    uint8_t *blk = malloc(n);
    if (!blk) return;
    memcpy(blk, lo, n);
    free(g_scopy[i].blk);
    g_scopy[i].st = st; g_scopy[i].blk = blk;
    st->code = blk + (st->code - lo);
    g_scopy_n++; g_scopy_bytes += (LONG64)n;
}
void nvn_vk_program_set(void *prog) {
    Prog *p = prog;
    SSrc s[3];
    if ((!g_m4_on && !g_m4_newonly) || p->st[2].state || p->st[3].state || p->st[4].state) return;
    {   static int on = -1;
        if (on < 0) on = getenv("SSBU_VK_STAGECOPY") && atoi(getenv("SSBU_VK_STAGECOPY"));
        if (on) { EnterCriticalSection(&g_sh_lock); stage_copy(&p->st[0], 0); stage_copy(&p->st[1], 1); stage_copy(&p->st[5], 5); LeaveCriticalSection(&g_sh_lock); }
    }
    int has[3] = {ssrc_of(&s[0], p, 0), ssrc_of(&s[1], p, 1), ssrc_of(&s[2], p, 5)};
    if (!g_m4_on && g_m4_newonly) {      /* 2026-11-27: a program whose every stage was translated by an earlier run is not handed over:
                                          * its stages are cache hits made at the first draw that needs them (pairs listed in
                                          * pipes.bin at start); a NEW stage is compiled now, while the game loads */
        int known = 1;
        for (int i = 0; i < 3 && known; i++) if (has[i]) {
            char path[160];
            snprintf(path, sizeof path, "%s/stage/%d_%016llx.var", vkc_dir(), s[i].stage, (unsigned long long)ssrc_hb(&s[i]));
            if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) known = 0;
        }
        if (known) { g_m4_known++; return; }
        g_m4_new++;
    }
    if (!has[0] && !has[2] && has[1]) {
        /* Session 7, SSBU_VK_FRAGONLY=1 (written at the end of the session, compiled, NOT RUN: off by default). A program
         * with a fragment stage and no vertex stage (the game binds stages of different programs) was never handed over:
         * its fragment stage was translated at its first draw. Believed to be the "code never handed over" stages of the
         * hold log (28-32 of the 29-34 stage holds of a first run: all fragment stages of programs set at start). */
        /* Session 8: RUN, and ON by default (SSBU_VK_FRAGONLY=0 = as before). First run on an empty cache, same exe, quiet PC:
         * off (s8e0) 24 stages made at a draw (297 ms) + 13 waited for (127 ms), 123 holds / 730 ms in all, 0 of 6 fight
         * windows clean; on (s8e1) 0 made + 4 waited for (29 ms), 81 holds / 250 ms, 6 of 8 clean. The price is at loading:
         * 7,740 stages made by the workers instead of 3,872, callers of nvnProgramSetShaders held 17.5 s instead of 7.4 s
         * over the whole first run (a second run reads them from the cache). */
        static int on = -1;
        if (on < 0) on = !(getenv("SSBU_VK_FRAGONLY") && !atoi(getenv("SSBU_VK_FRAGONLY")));
        if (on) { static const uint32_t zero[4]; if (holdlog_on()) { EnterCriticalSection(&g_sh_lock); ho_note(ssrc_hb(&s[1]), 0); LeaveCriticalSection(&g_sh_lock); } spawn_stage_fo(&s[1], zero); }
        return;
    }
    if (!has[0] && !has[2]) return;
    LONG64 ta = tk();
    size_t need = 0;
    for (int i = 0; i < 3; i++) if (has[i]) need += (size_t)s[i].code_len + s[i].cdata_size + 16;
    Job *j = calloc(1, sizeof *j + need);
    uint8_t *d = j->data;
    j->sshade = p->sample_shading;
    for (int i = 0; i < 3; i++) if (has[i]) job_copy_src(j, &d, i, &s[i]);
    uint64_t hn[2] = {0, 0};
    if (holdlog_on()) for (int i = 0; i < 2; i++) if (has[i]) hn[i] = ssrc_hb(&s[i]);      /* session 8: hashed before the lock is taken */
    LONG64 tb = tk();
    nvn_setsh_part[5] += tb - ta;
    EnterCriticalSection(&g_sh_lock);
    nvn_setsh_part[6] += tk() - tb;
    if (holdlog_on()) for (int i = 0; i < 2; i++) if (has[i]) ho_note(hn[i], 0);
    job_push(j);
    /* session 6: outside a fight (no compute dispatch in the last frame) the caller is also held while the container scan
     * still has work: loading ends when everything the container holds is ready */
    int fr = fight_recent();
    {   static int hold = -1;      /* Splat2nRecomp: the hold is off by default (SSBU_VK_SETHOLD=1 on): it kept Splatoon 2's scene load at ~1.4 s per program */
        if (hold < 0) hold = getenv("SSBU_VK_SETHOLD") && atoi(getenv("SSBU_VK_SETHOLD"));
        if (!hold) fr = 1;
    }
    /* session 7: in a fight the caller (the game's main thread) is not held at all: a draw that needs the program waits for it
     * on the render thread, a program not drawn in this frame costs nothing */
    if (!fr && (g_jq_queued - g_jq_done > (g_pw_nthread < g_pw_play ? g_pw_nthread : g_pw_play) || g_bq_queued > g_bq_done)) {
        LONG64 t0 = tk();
        LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
        while ((g_jq_queued - g_jq_done > (g_pw_nthread < g_pw_play ? g_pw_nthread : g_pw_play) || g_bq_queued > g_bq_done) && tk() - t0 < 30 * fq.QuadPart) WD_SLEEP(&g_sh_cv, &g_sh_lock, 100);
        g_set_held++; g_set_held_tk += tk() - t0;
        nvn_setsh_part[7] += tk() - t0;
    }
    LeaveCriticalSection(&g_sh_lock);
}
static int piperec_cmp(const void *a, const void *b) { return memcmp(a, b, sizeof(PipeRec)); }
static DWORD WINAPI pcache_periodic(void *arg) {      /* Splat2nRecomp: the pipeline cache written every 90 s (SPLAT_PCSAVE_S=<s>, 0 = off), so a
                                                      * killed or crashed run keeps what the driver compiled */
    (void)arg;
    int s = getenv("SPLAT_PCSAVE_S") ? atoi(getenv("SPLAT_PCSAVE_S")) : 90;
    if (s <= 0) return 0;
    for (;;) {      /* 2026-11-27 (performance): only when enough was compiled since the last save (serialising ~0.6 GB stalls play 1.5-2.3 s) */
        Sleep((DWORD)s * 1000u);
        if (g_pc_dirty - g_pc_dirty_saved >= 32) {
            if (area_on()) InterlockedExchange(&g_area_save_want, 1);      /* 2026-12-07: not during play (2-3 s stall): inside the next area hold, or at exit */
            else pcache_save_at(2, 0);
        }
    }
}
static void prewarm_start(void) {
    InitializeCriticalSection(&g_sh_lock); InitializeCriticalSection(&g_gpl_lock);
    { HANDLE h = CreateThread(NULL, 0, pcache_periodic, NULL, 0, NULL); if (h) { SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL); CloseHandle(h); } }
    InitializeConditionVariable(&g_sh_cv); InitializeConditionVariable(&g_jq_cv);
    CreateDirectoryA(vkc_dir(), NULL); CreateDirectoryA(vkc_file("spv"), NULL); CreateDirectoryA(vkc_file("stage"), NULL);
    if (getenv("SSBU_VK_CACHE")) printf("nvn_vk: cache folder %s (SSBU_VK_CACHE)\n", vkc_dir());
    {   HMODULE m = LoadLibraryA("splat_glslang.dll");
        g_glsl_to_spirv = m ? (void *)GetProcAddress(m, "ssbu_glsl_to_spirv") : NULL; g_spirv_free = m ? (void *)GetProcAddress(m, "ssbu_spirv_free") : NULL;
        if (!g_glsl_to_spirv || !g_spirv_free) vkd_fail("splat_glslang.dll cannot be loaded (tools/17_build_glslang.bat makes it)");
    }
    {   /* the driver's pipeline cache, ours on disk: keyed by GPU and driver version (the driver checks its own header too) */
        VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        void *data = NULL;
        snprintf(g_pcache_path, sizeof g_pcache_path, "%s/pipelines_%04x_%04x_%08x.bin", vkc_dir(), (unsigned)V.props.vendorID, (unsigned)V.props.deviceID, (unsigned)V.props.driverVersion);
        LONG64 tp0 = tk(), tp1;
        LARGE_INTEGER pfq; QueryPerformanceFrequency(&pfq);
        FILE *fp = fopen(g_pcache_path, "rb");
        if (fp) { _fseeki64(fp, 0, SEEK_END); long long n = _ftelli64(fp); _fseeki64(fp, 0, SEEK_SET); if (n > 0 && (data = malloc((size_t)n)) && fread(data, 1, (size_t)n, fp) == (size_t)n) { ci.initialDataSize = (size_t)n; ci.pInitialData = data; } fclose(fp); }
        tp1 = tk();
        if (vkCreatePipelineCache(V.device, &ci, NULL, &g_pcache) != VK_SUCCESS) { ci.initialDataSize = 0; ci.pInitialData = NULL; VKC(vkCreatePipelineCache(V.device, &ci, NULL, &g_pcache)); }
        /* session 11: what the whole-file read costs at every start (file read, then the driver taking the data) */
        printf("nvn_vk: pipeline cache %s: %llu KB read (file read %.0f ms, driver took it in %.0f ms: start-up time on the thread that creates the device)\n", g_pcache_path, (unsigned long long)(ci.initialDataSize >> 10), (double)(tp1 - tp0) * 1000.0 / (double)pfq.QuadPart, (double)(tk() - tp1) * 1000.0 / (double)pfq.QuadPart);
        free(data);
    }
    /* Blind prediction (pair x most used pass signatures) is OFF unless SSBU_VK_PREDICT=1: measured on a first run it made
     * 8,418 pipelines of which draws used 324, and kept the workers from the programs being handed over. The look-ahead
     * (scan_list below) names exactly what a batch needs instead. */
    g_predict = D.has_eds3 && D.has_vids && getenv("SSBU_VK_PREDICT") && atoi(getenv("SSBU_VK_PREDICT"));
    g_scan_on = D.has_eds3 && !(getenv("SSBU_VK_LOOKAHEAD") && !atoi(getenv("SSBU_VK_LOOKAHEAD")));
    g_cscan = getenv("SSBU_VK_CSCAN") && atoi(getenv("SSBU_VK_CSCAN"));   /* Splat2nRecomp: off by default (SSBU container layout) */                              /* session 6: the container scan */
    g_cpredict = D.has_eds3 && D.has_vids && !(getenv("SSBU_VK_CPREDICT") && !atoi(getenv("SSBU_VK_CPREDICT")));      /* and the pipelines of a container's pass signatures for all its pairs */
    g_cscan_log = getenv("SSBU_VK_CSCAN_LOG") && atoi(getenv("SSBU_VK_CSCAN_LOG"));
    if (getenv("SSBU_VK_CSCAN_STEP") && atoi(getenv("SSBU_VK_CSCAN_STEP")) >= 8) g_cscan_step = (uint64_t)atoi(getenv("SSBU_VK_CSCAN_STEP")) & ~7ull;
    if (getenv("SSBU_VK_CSCAN_REACH") && atoi(getenv("SSBU_VK_CSCAN_REACH")) > 0) g_cscan_reach = (uint64_t)atoi(getenv("SSBU_VK_CSCAN_REACH"));
    int ahead = !(getenv("SSBU_VK_PREWARM") && !atoi(getenv("SSBU_VK_PREWARM")));
    FILE *fp = ahead ? fopen(vkc_file(VK_PIPES_BIN), "rb") : NULL;
    if (fp) {
        fseek(fp, 0, SEEK_END); long n = ftell(fp); fseek(fp, 0, SEEK_SET);
        g_pw_rec = malloc((size_t)n + 1);
        g_pw_n = (int)(fread(g_pw_rec, sizeof(PipeRec), (size_t)n / sizeof(PipeRec), fp));
        fclose(fp);
        int kept = 0;
        qsort(g_pw_rec, (size_t)g_pw_n, sizeof(PipeRec), piperec_cmp);
        for (int i = 0; i < g_pw_n; i++) if (g_pw_rec[i].magic == PIPEREC_MAGIC && nvk_vl_rec_ok(&g_pw_rec[i].k) && (!kept || memcmp(&g_pw_rec[kept - 1], &g_pw_rec[i], sizeof(PipeRec)))) g_pw_rec[kept++] = g_pw_rec[i];
        g_pw_n = kept;
        {   /* 2026-12-09: the hot pipelines (pipes_hot.bin, pipe_hot_note) first; the file is rewritten without duplicates */
            FILE *hf = fopen(vkc_file("pipes_hot.bin"), "rb");
            PipeRec *hot = NULL; int nh = 0;
            if (hf) {
                fseek(hf, 0, SEEK_END); long hn = ftell(hf); fseek(hf, 0, SEEK_SET);
                hot = malloc((size_t)hn + sizeof(PipeRec));
                nh = hot ? (int)fread(hot, sizeof(PipeRec), (size_t)hn / sizeof(PipeRec), hf) : 0;
                fclose(hf);
            }
            if (nh) {
                qsort(hot, (size_t)nh, sizeof(PipeRec), piperec_cmp);
                int u = 0;
                for (int i = 0; i < nh; i++) if (hot[i].magic == PIPEREC_MAGIC && (!u || memcmp(&hot[u - 1], &hot[i], sizeof(PipeRec)))) hot[u++] = hot[i];
                nh = u;
                hf = fopen(vkc_file("pipes_hot.bin"), "wb");
                if (hf) { fwrite(hot, sizeof(PipeRec), (size_t)nh, hf); fclose(hf); }
                PipeRec *o = malloc(sizeof(PipeRec) * (size_t)(g_pw_n + 1));
                int a = 0;
                if (o) {
                    for (int pass = 0; pass < 2; pass++)
                        for (int i = 0; i < g_pw_n; i++) {
                            int is_hot = bsearch(&g_pw_rec[i], hot, (size_t)nh, sizeof(PipeRec), piperec_cmp) != NULL;
                            if (is_hot == (pass == 0)) { o[a++] = g_pw_rec[i]; if (pass == 0) g_pw_nhot++; }
                        }
                    memcpy(g_pw_rec, o, sizeof(PipeRec) * (size_t)g_pw_n);
                    free(o);
                }
            }
            free(hot);
            g_pw_hot_left = g_pw_nhot;
            printf("nvn_vk: hot pipelines (pipes_hot.bin: draws waited for them in earlier runs): %d of %d listed, made first; the first frame waits for them\n", g_pw_nhot, nh);
        }
    } else printf(ahead ? "nvn_vk: no ../cache/vk/pipes.bin: a first run on this PC; stages and pipelines are made when the game hands its programs over\n" : "nvn_vk: SSBU_VK_PREWARM=0: the pipeline list of earlier runs is not read\n");
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    g_pw_nthread = (int)si.dwNumberOfProcessors - 2;
    if (g_pw_nthread < 1) g_pw_nthread = 1;
    if (g_pw_nthread > 16) g_pw_nthread = 16;
    /* Splat2nRecomp (2026-11-27, runs 135-137): at most 4 by default. 14 workers on an 8-core AMD laptop fought over the driver's
     * pipeline-cache lock: ~5000 stage libraries (mostly cache HITS) cost 830 s of driver time in a 3-minute run and the game
     * ran at ~15 fps in character creation; with 4: 190 s and ~25 fps. SSBU_VK_WORKERS=<n> overrides. */
    /* 2026-12-10 (E058): the start-up list is now made while the game waits (nothing else runs), so up to 8 work on it
     * (measured on the 16-thread laptop: the first frame waited 7.3 s with 8, 21.4 s with 4); after the list, workers
     * past the first 4 end, so play keeps the 4 above. SSBU_VK_WORKERS=<n> sets both. */
    g_pw_play = g_pw_nthread > 4 ? 4 : g_pw_nthread;
    if (g_pw_nthread > 8) g_pw_nthread = 8;
    if (getenv("SSBU_VK_WORKERS") && atoi(getenv("SSBU_VK_WORKERS")) > 0 && atoi(getenv("SSBU_VK_WORKERS")) <= 16) g_pw_play = g_pw_nthread = atoi(getenv("SSBU_VK_WORKERS"));
    g_pw_gate = CreateEventA(NULL, TRUE, FALSE, NULL);
    g_pw_hot_gate = CreateEventA(NULL, TRUE, g_pw_nhot == 0, NULL);
    g_pw_left = g_pw_nthread;
    InitializeConditionVariable(&g_pw_load_cv);
    g_pw_profile_on = getenv("SSBU_VK_PREWARM_PROFILE") && atoi(getenv("SSBU_VK_PREWARM_PROFILE"));      /* PR #33: nvn_vk_prewarm.h */
    g_pw_t0 = tk();
    for (int i = 0; i < g_pw_nthread; i++) g_pw_thread[i] = CreateThread(NULL, 0, pw_main, (void *)(uintptr_t)i, 0, NULL);
    g_m4_on = !(getenv("SSBU_VK_HANDOVER") && !atoi(getenv("SSBU_VK_HANDOVER")));
    g_m4_newonly = getenv("SSBU_VK_HANDOVER") && !strcmp(getenv("SSBU_VK_HANDOVER"), "new");
    printf("nvn_vk: %d pipelines listed in ../cache/vk/pipes.bin; %d worker threads; programs are handed to them when the game sets their shaders: %s; key prediction: %s\n", g_pw_n, g_pw_nthread,
           g_m4_on ? "yes" : g_m4_newonly ? "only those with a stage never translated before (SSBU_VK_HANDOVER=new)" : "no (SSBU_VK_HANDOVER=0)", g_predict ? "blind (SSBU_VK_PREDICT=1)" : g_scan_on ? "look-ahead of every batch" : D.has_eds3 ? "none (SSBU_VK_LOOKAHEAD=0)" : "none (blend state is part of the key on this GPU)");
    if (!(getenv("SSBU_VK_PREWARM_BENCH") && atoi(getenv("SSBU_VK_PREWARM_BENCH")))) prep_start();      /* PR #33: the bench measures the prewarm alone (vkd_init) */
}
/* ---------------------------------------------------------------- look-ahead: what a batch will draw, before it is replayed
 * The lists of a submitted batch are read once for the (stage pair, pass formats, topology class) of every draw. A
 * combination not met before whose stages or pipeline do not exist goes to the FRONT of the worker queue; the replay that
 * follows then finds them made, waits for the one being made, or makes a queued one itself: the work of a frame that needs
 * many new pipelines at once (the first frame of a fight) is spread over all cores instead of done one by one at the draws.
 * Not followed: integer texture formats (taken as bound now) and, without extended dynamic state 3, anything. */
typedef struct { Prog *prog[2]; int ncol, nattr, sig_ok, attr_new; TargetRef col[8], depth; uint32_t vattr[32], ints, sints, sig_tag; uint8_t logic; PKey sig; } Scan;
static uint64_t g_scan_seen[8192];
static void scan_sig(Scan *s) {
    memset(&s->sig, 0, sizeof s->sig);
    s->sig_ok = pkey_targets_of(&s->sig, s->ncol, s->col, &s->depth) && (s->ncol || s->depth.tex);
    s->sig_tag = (uint32_t)fnv(0xcbf29ce484222325ULL, &s->sig, sizeof s->sig);
}
static void scan_begin(Scan *s) {
    s->prog[0] = RN.prog[0]; s->prog[1] = RN.prog[1]; s->ncol = RN.ncol; memcpy(s->col, RN.col, sizeof s->col); s->depth = RN.depth;
    s->nattr = RN.nattr; memcpy(s->vattr, RN.vattr, sizeof s->vattr); s->attr_new = 1; s->logic = RN.logic;
    scan_sig(s);
}
static void scan_draw(Scan *s, unsigned prim) {
    static const uint8_t tclass[7] = {0, 1, 1, 1, 2, 2, 2};
    Prog *p0 = s->prog[0], *p1 = s->prog[1];
    if (!p0 || prim > 6 || !s->sig_ok || !p0->st[0].code || (p1 && !p1->st[1].code) || p0->dead || (p1 && p1->dead)) return;
    if (s->attr_new) {                             /* which attributes are integers (as draw_prepare) */
        s->ints = s->sints = 0; s->attr_new = 0;
        for (int i = 0; i < 16 && i < s->nattr; i++) {
            int nf = (int)(s->vattr[i] & 0xff), k = nf >= 0x6D ? nf - 0x6D : (nf - 1) % 12;
            if (((nf >= 1 && nf <= 0x30) || (nf >= 0x6D && nf <= 0x78)) && (k == 2 || k == 3 || k == 7 || k == 8 || k == 10 || k == 11)) { s->ints |= 1u << i; if (k == 3 || k == 8 || k == 11) s->sints |= 1u << i; }
            if (nf == 0x3E) s->ints |= 1u << i;
            if (nf == 0x6A) { s->ints |= 1u << i; s->sints |= 1u << i; }
        }
    }
    uint64_t w[6] = {(uint64_t)(uintptr_t)p0->st[0].code ^ ((uint64_t)p0->serial << 44), p1 ? (uint64_t)(uintptr_t)p1->st[1].code ^ ((uint64_t)p1->serial << 44) : 0, s->sig_tag, tclass[prim] | (uint64_t)s->logic << 8 | (uint64_t)(p1 ? p1->sample_shading & 1 : 0) << 16,
                     (uint64_t)s->ints << 32 | s->sints, (uint64_t)RN.tex_int[0] << 32 | RN.tex_int[1]};
    uint64_t tag = fnv(0xcbf29ce484222325ULL, w, sizeof w) | 1;
    unsigned slot = (unsigned)(tag >> 20) & 8191;
    if (g_scan_seen[slot] == tag) return;
    g_scan_seen[slot] = tag;
    uint32_t key0[4] = {s->ints, s->sints, RN.tex_int[0], RN.tex_sint[0]}, key1[4] = {0, 0, RN.tex_int[1], RN.tex_sint[1]};
    VStage *vs = p0->st[0].vk, *fs = p1 ? p1->st[1].vk : NULL;
    int fs_made = !p1 || (fs && fs->state == 2 && fs->fo == 0 && key_fits(1, key1, fs->key, fs->dep, fs->tex_units));
    int vs_made = fs_made && vs && vs->state == 2 && key_fits(0, key0, vs->key, vs->dep, vs->tex_units) && vs->fo == (fs && fs->ok ? fs->in_attr & ~(vs->out_attr & ~vs->fo) : 0);
    PKey k = s->sig;
    k.topo_class = tclass[prim]; k.logic = s->logic; k.sshade = p1 ? (uint8_t)p1->sample_shading : 0;
    if (vs_made && fs_made) {
        if (!vs->ok || (fs && !fs->ok) || !D.has_vids) return;      /* V_novids: the look-ahead does not know the vertex layout */
        k.vs = vs->id; k.fs = fs ? fs->id : 0;
        uint64_t h = fnv(0xcbf29ce484222325ULL, &k, sizeof k);
        EnterCriticalSection(&g_sh_lock);
        Pipe *pf = pipe_find(&k, h);
        if (!pf || pf->state == 0) {               /* not there, or waiting in the background queue: to the front */
            Job *j = calloc(1, sizeof *j);
            j->kind = 1; j->pipe = pf ? pf : pipe_new(&k, vs, fs, h, 0);
            job_push_front(j);
            g_scan_pipes++;
        }
        LeaveCriticalSection(&g_sh_lock);
        return;
    }
    SSrc a, b;
    if (!ssrc_of(&a, p0, 0)) return;
    int has_f = p1 && ssrc_of(&b, p1, 1);
    Job *j = calloc(1, sizeof *j + (size_t)a.code_len + a.cdata_size + 16 + (has_f ? (size_t)b.code_len + b.cdata_size + 16 : 0));
    uint8_t *d = j->data;
    j->kind = 2; j->k = k; memcpy(j->key0, key0, 16); memcpy(j->key1, key1, 16);
    job_copy_src(j, &d, 0, &a);
    if (has_f) job_copy_src(j, &d, 1, &b);
    EnterCriticalSection(&g_sh_lock);
    job_push_front(j);
    g_scan_jobs++;
    LeaveCriticalSection(&g_sh_lock);
}
static void scan_list(uint64_t handle, int depth, Scan *s) {
    size_t len = 0;
    uint8_t *data = nvn_front_list(handle, &len);
    if (!data) return;
    for (size_t off = 0; off + sizeof(Cmd) <= len;) {
        const Cmd *m = (const Cmd *)(data + off);
        const uint64_t *a = m->a;
        if (m->size < sizeof(Cmd)) break;
        switch (m->op) {
        case OP_PROGRAM: for (int st = 0; st < 2; st++) if (a[1] & (1u << st)) { Prog *p = P(a[0]); s->prog[st] = p && !p->dead && p->st[st].state ? p : NULL; } break;
        case OP_TARGETS: {
            const TargetRef *col = (const TargetRef *)BLOB(m), *dep = col + 8;
            int n = (int)a[0] < 8 ? (int)a[0] : 8;
            memset(s->col, 0, sizeof s->col); memset(&s->depth, 0, sizeof s->depth); s->ncol = 0;
            for (int i = 0; i < n; i++) if (col[i].tex && !col[i].tex->dead) { s->col[i] = col[i]; s->ncol = i + 1; }
            if (dep->tex && !dep->tex->dead) s->depth = *dep;
            scan_sig(s);
            break;
        }
        case OP_VATTR: s->nattr = (int)a[0] < 32 ? (int)a[0] : 32; memcpy(s->vattr, BLOB(m), (size_t)s->nattr * 4); s->attr_new = 1; break;
        case OP_COLOR: s->logic = ((const uint8_t *)&a[0])[1]; break;
        case OP_DRAW_ARRAYS: case OP_DRAW_ELEMENTS: scan_draw(s, (unsigned)a[0]); break;
        case OP_CALL: for (int i = 0; i < (int)a[0]; i++) { uint64_t h; memcpy(&h, BLOB(m) + i * 8, 8); if (depth < 8) scan_list(h, depth + 1, s); } break;
        default: break;
        }
        off += m->size;
    }
}
/* Splat2nRecomp: shader jobs done / queued so far (stages + pipelines, the startup list included), for the window title (display.c) */
void nvn_vk_shader_progress(long long *done, long long *queued) {
    int pw_over = !g_pw_gate || WaitForSingleObject(g_pw_gate, 0) == WAIT_OBJECT_0;
    *done = (long long)(g_jq_done + g_pw_pipes);
    *queued = (long long)(g_jq_queued + (pw_over ? g_pw_pipes : g_pw_n));
}
static void prewarm_wait(void) {                   /* render thread, before its first batch */
    if (g_pw_waited) return;
    g_pw_waited = 1;
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    LONG64 t0 = tk();
    /* 2026-12-10 (user, E058: lighting went wrong when the game started with ~2/3 of these still loading): the first frame
     * now waits for EVERY listed pipeline (~9800, ~5-6 s) behind the loading animation and its "Loading shaders x/y"
     * counter, once, at the start only. SSBU_VK_PREWARM_WAIT_MS=<ms> sets a limit again (the old default was 2000). */
    DWORD wait_ms = getenv("SSBU_VK_PREWARM_WAIT_MS") ? (DWORD)atoi(getenv("SSBU_VK_PREWARM_WAIT_MS")) : INFINITE;
    /* 2026-12-08 (user: the window said "compiling shaders" and the start paused): pipes.bin grew to ~8900 pipelines (every
     * one drawn on this PC); linking them from the cache took 35 s on 4 threads and the first frame waited 29 s. Now the
     * game starts after the wait in any mode: without async shaders a draw whose pipeline a worker is making waits for
     * that one (state 1), one not started yet is made on the spot: nothing is skipped. */
    if (g_pw_hot_gate && g_pw_nhot) {              /* 2026-12-09: the hot pipelines first (pipes_hot.bin): a one-time wait at the loading, not a dip in play */
        DWORD hot_ms = getenv("SPLAT_HOT_WAIT_MS") ? (DWORD)atoi(getenv("SPLAT_HOT_WAIT_MS")) : 30000;
        LONG64 th = tk();
        DWORD w = WaitForSingleObject(g_pw_hot_gate, hot_ms);
        printf("nvn_vk: hot pipelines: %d %s after %.0f ms\n", g_pw_nhot, w == WAIT_TIMEOUT ? "NOT all made (SPLAT_HOT_WAIT_MS reached; the rest go on in the background)" : "made", (double)(tk() - th) * 1000.0 / (double)fq.QuadPart);
        fflush(stdout);
    }
    DWORD wr = WAIT_TIMEOUT;
    {   /* in slices: a window closed during the wait ends it at once (display.c g_display_close) */
        extern volatile LONG g_display_close;
        LONG64 tw = tk();
        for (;;) {
            wr = WaitForSingleObject(g_pw_gate, 100);
            if (wr != WAIT_TIMEOUT || g_display_close) break;
            if (wait_ms != INFINITE && (double)(tk() - tw) * 1000.0 / (double)fq.QuadPart >= (double)wait_ms) break;
        }
    }
    if (wr == WAIT_TIMEOUT) {
        /* Splat2nRecomp: AMD takes ~20 s per whole pipeline on a cold cache; do not hold the first frame for all of them. The
         * workers go on (their records stay allocated); a draw whose pipeline is not made yet is left out (skip_active) */
        printf("nvn_vk: pipelines made ahead: not finished after the wait (%lld of %d; SSBU_VK_PREWARM_WAIT_MS): the game starts, the rest are made in the background\n", (long long)g_pw_pipes, g_pw_n);
        fflush(stdout);
        return;
    }
    WaitForSingleObject(g_pw_gate, INFINITE);
    printf("nvn_vk: pipelines made ahead: %lld of %d listed (%lld stages from their records, %lld entries without their stage files) in %.0f ms on %d threads; the first batch waited %.0f ms for them\n",
           (long long)g_pw_pipes, g_pw_n, (long long)g_pw_stages, (long long)g_pw_failed, (double)(g_pw_t1 - g_pw_t0) * 1000.0 / (double)fq.QuadPart, g_pw_nthread, (double)(tk() - t0) * 1000.0 / (double)fq.QuadPart);
    fflush(stdout);
    pw_profile_report(g_pw_nthread);               /* PR #33: SSBU_VK_PREWARM_PROFILE=1 */
    pw_loads_free();
    free(g_pw_rec); g_pw_rec = NULL;
}
static void m4_report(void) {
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    if (D.has_gpl) {
        double q = 1000.0 / (double)fq.QuadPart;
        printf("nvn_vk_gpl: pair libraries compiled by the workers: %lld (%.0f ms of worker time; %lld of them asked for as shared vertex stage x fragment stage without a program of its own: %d such fragment stages, %d shared vertex stages); "
               "PAIR LIBRARY COMPILED AT A DRAW (a hold): %lld, %.1f ms, longest %.2f ms; waited for at a draw or by a worker: %lld, %.1f ms | pipelines LINKED at a draw from ready libraries: %lld (%lld in fight frames), %.1f ms in all, longest %.2f ms; linked by workers: %lld, %.0f ms; %d fragment output libraries\n",
               (long long)g_gpl_made, (double)g_gpl_made_tk * q, (long long)g_gpl_cross, g_nfo, g_nshvs, (long long)g_gpl_draw, (double)g_gpl_draw_tk * q, (double)g_gpl_draw_max * q, (long long)g_gpl_wait, (double)g_gpl_wait_tk * q,
               (long long)g_gpl_dlink, (long long)g_gpl_dlink_fight, (double)g_gpl_dlink_tk * q, (double)g_gpl_dlink_max * q, (long long)g_gpl_link, (double)g_gpl_link_tk * q, g_nolib);
    }
    printf("nvn_vk_hot: %lld pipelines a draw waited for or made with a library this run were added to pipes_hot.bin (made first at the next start)\n", (long long)g_hot_new);
    if (D.has_gpl) {
        double q2 = 1000.0 / (double)fq.QuadPart;
        printf("nvn_vk_feedback: the driver's creation feedback: stage libraries: %lld pipeline-cache HITS, %lld COMPILED NOW (%.0f ms of driver time), %lld without feedback | links: %lld hits, %lld compiled now (%.0f ms), %lld without feedback | "
               "on the render thread in FIGHT frames: libraries %lld hits (%.1f ms) / %lld compiled (%.1f ms); links %lld hits (%.1f ms) / %lld not hits (%.1f ms)\n",
               (long long)g_fb_hit[0], (long long)g_fb_miss[0], (double)g_fb_miss_ns[0] / 1e6, (long long)g_fb_none[0], (long long)g_fb_hit[1], (long long)g_fb_miss[1], (double)g_fb_miss_ns[1] / 1e6, (long long)g_fb_none[1],
               (long long)g_fb_fhit[0], (double)g_fb_fhit_tk[0] * q2, (long long)g_fb_fmiss[0], (double)g_fb_fmiss_tk[0] * q2, (long long)g_fb_fhit[1], (double)g_fb_fhit_tk[1] * q2, (long long)g_fb_fmiss[1], (double)g_fb_fmiss_tk[1] * q2);
    }
    if (D.has_gpl) printf("nvn_vk_gpl: mode %s; pipelines linked again with optimisation by the workers: %lld of %lld queued, %.0f ms of worker time\n", gpl_sep() ? "2 (a library per stage)" : "1 (a library per stage pair)", (long long)g_gpl_opt_n, (long long)g_gpl_opt_q, (double)g_gpl_opt_tk * 1000.0 / (double)fq.QuadPart);
    { void nvn_vk_texhealth_report(void); nvn_vk_texhealth_report(); }      /* texture health (E081 class), nvn_vk_draw.c */
    printf("nvn_vk_skip: shader_wait = %s; draws left out because a stage or pipeline was not ready: %lld in %lld frames (stage not ready %lld, pipeline not ready %lld)\n", skip_on() ? "skip (near a fight)" : "hold (the default)", (long long)g_skip_n, (long long)g_skip_frames, (long long)g_skip_stage, (long long)g_skip_pipe);
    if (area_on()) printf("nvn_vk_prep: AREA MODE at exit: %lld game files opened, %lld containers queued by them; %lld containers prepared at their loading in this run, %lld were prepared already; stages left out (over SPLAT_PREP_BIG, first-run pass only) %lld; area jobs still pending %lld\n",
                          (long long)g_area_opens, (long long)g_area_hits, (long long)g_area_ann, (long long)g_area_skip, (long long)g_pdbg_bigskip, (long long)g_area_pending);
        {   LARGE_INTEGER gf; QueryPerformanceFrequency(&gf);      /* Splat2nRecomp 2026-12-07: what the giants really cost (the screen's estimate learns from this) */
            printf("nvn_vk_pack: at exit: %lld giant stages (over %d bytes) made in this run, %.0f s of worker time, %.1f s each on average, %.2f ms per KB^2 (%d at a time); weight done %lld of %lld queued\n",
                   (long long)g_big_n, prep_big(), (double)g_big_tk_done / (double)gf.QuadPart, g_big_n ? (double)g_big_tk_done / (double)gf.QuadPart / (double)g_big_n : 0.0,
                   big_secs_per_wt() * 1000.5 * 1000.0, big_par(), (long long)g_wt_done, (long long)g_wt_queued);
        }
    if (g_pix_ready) printf("nvn_vk_prep: containers announced whole from the index: %lld because a pool was laid over their code, %lld because one of their programs was handed over (%lld of all these while IN A FIGHT), %lld variations queued; pools looked up: %lld found in the index, %lld not; programs handed over whose variation several files hold (no container named): %lld; header searches not made near a fight: %lld\n",
                            (long long)g_pix_ann_pool, (long long)g_pix_ann_prog, (long long)g_pix_ann_fight, (long long)g_pix_ann_vars, (long long)g_pix_pool_hit, (long long)g_pix_pool_miss, (long long)g_pix_ambiguous, (long long)g_cs_skipped);
    if (g_prep_state == 1 || g_prep_state == 2) { prep_line(g_prep_state == 2 ? "report (finished)" : "report (NOT finished)"); printf("nvn_vk_prep: fight frames that passed while it ran: %lld; times the render thread raised the workers' priority because it had to wait for one: %lld; loading-screen frames that also waited for the containers kept in memory: %lld, %.0f ms in all\n", (long long)g_prep_fight_frames, (long long)g_boosts, (long long)g_bar_keep_n, (double)g_bar_keep_tk * 1000.0 / (double)fq.QuadPart); }
    printf("nvn_vk_barrier: loading-screen frames held for the workers: %lld, %.0f ms in all, longest %.0f ms, time-outs %lld | progress bar: %lld extra presents of a held loading screen, %lld normal frames with the thin bar (store / preparation running, no fight near)\n", (long long)g_bar_n, (double)g_bar_tk * 1000.0 / (double)fq.QuadPart, (double)g_bar_max * 1000.0 / (double)fq.QuadPart, (long long)g_bar_timeout, (long long)g_ovl_presents, (long long)g_ovl_frames);
    for (int i = 0; i < g_rtlog_n; i++) printf("nvn_vk_rt: %d x %d (mip level %d), %d colour targets (first format 0x%x), depth format 0x%x: %lld passes, %lld of them in fight frames, first in frame %lld\n", g_rtlog[i].w, g_rtlog[i].h, g_rtlog[i].lv, g_rtlog[i].ncol, g_rtlog[i].cf, g_rtlog[i].df, g_rtlog[i].n, g_rtlog[i].fight, g_rtlog[i].first);
    double k = 1000.0 / (double)fq.QuadPart;
    LONG64 n = 0, t = 0;
    for (int i = 0; i < H_N; i++) { n += g_hold_n[i]; t += g_hold_tk[i]; }
    printf("nvn_vk: texture descriptor sets: %lld reused after a full comparison of their lists, %lld hash hits with a different list (given a set of their own); samplers given a dummy because the texture is of another kind than the shader declares: %lld\n", (long long)R.sets_reused, (long long)R.tset_collisions, (long long)R.dummy_kind);
    printf("nvn_vk_m4: holds of the render thread at a draw: %lld, %.0f ms in all, longest %.1f ms (stage made at the draw %lld / %.0f ms, stage waited for %lld / %.0f ms, pipeline made at the draw %lld / %.0f ms, pipeline waited for %lld / %.0f ms)\n",
           (long long)n, (double)t * k, (double)g_hold_max * k, (long long)g_hold_n[0], (double)g_hold_tk[0] * k, (long long)g_hold_n[1], (double)g_hold_tk[1] * k, (long long)g_hold_n[2], (double)g_hold_tk[2] * k, (long long)g_hold_n[3], (double)g_hold_tk[3] * k);
    printf("nvn_vk_m4: workers: %lld programs handed over, %lld stages made by them, %lld pipelines made by them; look-ahead: %lld pipelines and %lld draws with stages still to make sent ahead, %.0f ms of reading in all; blind prediction: %lld keys, %lld used; pass signatures %d; nvnProgramSetShaders held its caller %lld times, %.0f ms in all\n",
           (long long)g_w_progs, (long long)g_w_stages, (long long)g_w_pipes, (long long)g_scan_pipes, (long long)g_scan_jobs, (double)g_tm[9] * k, (long long)g_pred_made, (long long)g_pred_used, g_nsig, (long long)g_set_held, (double)g_set_held_tk * k);
    if (g_m4_newonly) printf("nvn_vk_m4: hand-over of new programs only: %lld programs set with every stage known (left to their first draw), %lld with a new stage (handed over)\n", (long long)g_m4_known, (long long)g_m4_new);
    printf("nvn_vk_cscan: searches for a container header: %lld made (%lld given up at their time budget); answered by an interval a failed search had proved empty: %lld at once, %lld after looking at the steps above it\n", (long long)g_cs_search, (long long)g_cs_gaveup, (long long)g_cs_neg_hit, (long long)g_cs_neg_ext);
    printf("nvn_vk_cscan: container scan %s: %lld containers scanned (%d known), %lld variations, %lld handed to the workers (%lld KB of code copied), %lld pairs found, %.0f ms of the guest threads' time; pipelines made for a container's pass signatures: %lld (counted in the keys above), background jobs %lld queued / %lld done\n",
           g_cscan ? "on" : "off (SSBU_VK_CSCAN=0)", (long long)g_cs_scans, g_ncont, (long long)g_cs_vars, (long long)g_cs_jobs, (long long)(g_cs_bytes >> 10), (long long)g_cs_pairs, (double)g_cs_tk * k, (long long)g_cs_pred, (long long)g_bq_queued, (long long)g_bq_done);
}
static void m4_stop(void) {
    if (!g_pw_nthread) return;
    prewarm_wait();
    EnterCriticalSection(&g_sh_lock);
    g_m4_on = 0; g_m4_quit = 1;
    WakeAllConditionVariable(&g_jq_cv);
    LeaveCriticalSection(&g_sh_lock);
    WaitForMultipleObjects((DWORD)g_pw_nthread, g_pw_thread, TRUE, 60000);
    for (int i = 0; i < g_pw_nthread; i++) CloseHandle(g_pw_thread[i]);
    g_pw_nthread = 0;
    if (g_prep_thread) { WaitForSingleObject(g_prep_thread, 30000); CloseHandle(g_prep_thread); g_prep_thread = NULL; }
    m4_report();
}
/* ---- Session 12: WHERE the driver's pipeline cache is written. The owner's freeze (2026-10-12): the preparation thread, at
 * its end, called vkGetPipelineCacheData on the ONE live cache (0.9-1 GB; twice: size, then data) while the game was being
 * played. The driver serialises under the cache's own lock; every pipeline creation and every library link of a draw takes
 * the same lock, so the render thread stood still for as long as the serialisation took, and the serialising thread ran BELOW
 * normal priority: on a PC whose CPUs are busy it is hardly scheduled, so seconds became a minute (a priority inversion
 * through the driver's lock). Now the live cache is serialised only (1) by the render thread itself while the loading barrier
 * holds a loading screen (no draw is waiting, the thread that holds the lock is the one that would wait for it, the file is
 * written by a thread of its own), and (2) on the exit path. The preparation's marker is written with the file, not before:
 * a run that dies before either leaves no marker and the next start prepares again (record reads and cache hits).
 * One call with a buffer sized from the file on disk instead of two (the size query serialises too); the two-call form is
 * the fallback. SSBU_VK_PCSAVE=prep = the old behaviour (the preparation thread saves at once): for the comparison only. */
static char g_prep_marker[240];
static volatile LONG g_pcsave_want;                /* the preparation finished: cache + marker to be written at the next safe point */
static volatile LONG64 g_gap_prev, g_gap_max;      /* nvn_vk_draw.c vk_present2: the longest time between two frames that reached the window since g_gap_max was cleared */
static int g_prep_limited;                         /* SSBU_VK_PREP_LIMIT (test): not the whole game: no marker */
static HANDLE g_pcw_thread;
static volatile LONG g_pc_last_ok = -1;            /* 2026-12-08: the last write of the file worked (1) or not (0) (the shader builder lists containers only after one) */
typedef struct { void *data; size_t n; int marker, where, one_call, prio; LONG64 t_get, t_q; } PcWrite;
static void pcache_write(PcWrite *w) {
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    char tmp[176];
    LONG64 t0 = tk();
    int ok = 0;
    snprintf(tmp, sizeof tmp, "%s.tmp", g_pcache_path);
    FILE *fp = fopen(tmp, "wb");
    if (fp) { ok = fwrite(w->data, 1, w->n, fp) == w->n; fclose(fp); if (ok) ok = MoveFileExA(tmp, g_pcache_path, MOVEFILE_REPLACE_EXISTING) != 0; }
    LONG64 t1 = tk();
    InterlockedExchange(&g_pc_last_ok, ok);
    if (w->where == 2) Sleep(300);                 /* the frame that was held behind the driver's lock has been presented by now */
    printf("nvn_vk: pipeline cache %s: %llu KB, %s; vkGetPipelineCacheData %.0f ms (%s), on a thread of priority %d; file written in %.0f ms%s; longest time between two presented frames while the cache was read out: %.0f ms (frame %lld, %s)\n",
           ok ? "saved" : "NOT SAVED (the file could not be written)", (unsigned long long)(w->n >> 10),
           w->where == 0 ? "on the exit path" : w->where == 1 ? "by the render thread inside a held loading screen" : w->where == 3 ? "by the background shader builder (no game runs)" : "BY THE PREPARATION THREAD DURING PLAY (SSBU_VK_PCSAVE=prep: the behaviour before session 12)",
           (double)w->t_get * 1000.0 / (double)fq.QuadPart, w->one_call ? "one call" : "two calls: size, then data", w->prio, (double)(t1 - t0) * 1000.0 / (double)fq.QuadPart, w->where == 1 ? " by a thread of its own" : "",
           (double)g_gap_max * 1000.0 / (double)fq.QuadPart, (long long)nvn_front_frame_next(), g_in_fight ? "IN A FIGHT" : "no fight");
    if (ok && w->marker && !g_prep_limited && g_prep_marker[0]) {
        FILE *mf = fopen(g_prep_marker, "wb");
        if (mf) { fprintf(mf, "%d containers, %lld variations\n", g_prep_nfiles, (long long)g_prep_vars); fclose(mf); printf("nvn_vk_prep: marker %s written with the pipeline cache: the next start skips the preparation\n", g_prep_marker); }
    }
    fflush(stdout);
    free(w->data);
}
static DWORD WINAPI pcw_main(void *arg) { PcWrite *w = arg; pcache_write(w); free(w); return 0; }
/* TEST ONLY (with SSBU_VK_PCSAVE=prep): while the preparation thread reads the cache out, this thread (normal priority) makes
 * the library of a stage that already has one, again and again: a hit of the same pipeline cache, what a draw's link or a
 * worker does. Its longest call says whether the driver makes pipeline creation wait behind vkGetPipelineCacheData. */
static volatile LONG g_pcprobe_stop;
static LONG64 g_pcprobe_max, g_pcprobe_n, g_pcprobe_before;
static DWORD WINAPI pcprobe_main(void *arg) {
    VStage *src = NULL;
    (void)arg;
    EnterCriticalSection(&g_sh_lock);
    for (int i = 0; i < 4096 && !src; i++) for (VStage *v = g_vstage[i]; v; v = v->next) if (v->ok && v->stage == 1 && v->lib_state == 2 && v->mod && !v->temp) { src = v; break; }
    LeaveCriticalSection(&g_sh_lock);
    if (!src) return 0;
    for (int round = 0; !g_pcprobe_stop || round < 20; round++) {
        static VStage t;
        int how;
        t = *src; t.lib = NULL; t.lib2 = NULL; t.lib_state = 0; t.lib2_state = 0; t.temp = 1;
        LONG64 t0 = tk();
        stagelib_ensure(&t, 0, &how);
        LONG64 dt = tk() - t0;
        if (t.lib) vkDestroyPipeline(V.device, t.lib, NULL);
        if (round < 20) { if (dt > g_pcprobe_before) g_pcprobe_before = dt; if (round == 19) SetEvent((HANDLE)arg); }      /* 20 calls before the read-out begins */
        else { g_pcprobe_n++; if (dt > g_pcprobe_max) g_pcprobe_max = dt; }
        Sleep(2);
    }
    return 0;
}
/* where: 0 the exit path, 1 the render thread inside a held loading screen, 2 the preparation thread at once (old behaviour) */
static void pcache_save_at(int where, int marker) {
    size_t n = 0;
    VkResult r = VK_INCOMPLETE;
    void *data = NULL;
    int one = 0;
    if (!g_pcache) return;
    if (where == 0) {       /* session 14: the exit path rewrote the whole file (0.9 GB: 5-11 s with the window still there) even when nothing was added */
        const char *e = getenv("SSBU_VK_PCSAVE");
        WIN32_FILE_ATTRIBUTE_DATA fa0;
        LONG64 added = g_pc_dirty - g_pc_dirty_saved;
        int have_file = GetFileAttributesExA(g_pcache_path, GetFileExInfoStandard, &fa0) && (fa0.nFileSizeLow || fa0.nFileSizeHigh);
        if (have_file && !marker && added < 8 && !(e && !strcmp(e, "always"))) {      /* under 8 new entries: not worth 0.9 GB of writing (run s14prep1: 1 entry = 11 s of exit); they are made again next time, a few ms */
            printf("nvn_vk: pipeline cache NOT rewritten at exit: %lld creations were added since %s (under 8: not worth rewriting the file; SSBU_VK_PCSAVE=always writes it anyway)\n", (long long)added, g_pc_dirty_saved ? "the last save of this run" : "it was read at start");
            fflush(stdout);
            return;
        }
        printf("nvn_vk: pipeline cache: %lld creations since %s were not in it%s: written at exit\n", (long long)added, g_pc_dirty_saved ? "the last save" : "the start", marker ? " and the preparation's marker is due" : !have_file ? " and there is no file yet" : "");
    }
    g_pc_dirty_saved = g_pc_dirty;
    if (g_pcw_thread) { WaitForSingleObject(g_pcw_thread, where ? 0 : 60000); if (where && WaitForSingleObject(g_pcw_thread, 0) != WAIT_OBJECT_0) return; CloseHandle(g_pcw_thread); g_pcw_thread = NULL; }
    HANDLE probe = NULL, ready = NULL;
    if (where == 2 && getenv("SSBU_VK_PCSAVE") && !strcmp(getenv("SSBU_VK_PCSAVE"), "prep")) { ready = CreateEventA(NULL, TRUE, FALSE, NULL);      /* the TEST probe: only in its comparison mode */ g_pcprobe_stop = 0; probe = CreateThread(NULL, 0, pcprobe_main, ready, 0, NULL); WaitForSingleObject(ready, 3000); }
    g_gap_max = 0;
    LONG64 t0 = tk();
    if (where != 2) {                             /* one call: the buffer is sized from the file of the last save */
        WIN32_FILE_ATTRIBUTE_DATA fa;
        if (GetFileAttributesExA(g_pcache_path, GetFileExInfoStandard, &fa) && (fa.nFileSizeLow || fa.nFileSizeHigh)) {
            n = (size_t)(((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow);
            n += n / 8 + (64u << 20);
            if ((data = malloc(n)) != NULL) { r = vkGetPipelineCacheData(V.device, g_pcache, &n, data); if (r == VK_SUCCESS) one = 1; else { free(data); data = NULL; } }
        }
    }
    if (!data) {
        n = 0;
        if (vkGetPipelineCacheData(V.device, g_pcache, &n, NULL) != VK_SUCCESS || !n) return;
        if (!(data = malloc(n))) return;
        if (vkGetPipelineCacheData(V.device, g_pcache, &n, data) != VK_SUCCESS) { free(data); return; }
    }
    if (probe) {
        LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
        g_pcprobe_stop = 1; WaitForSingleObject(probe, 30000); CloseHandle(probe); CloseHandle(ready);
        printf("nvn_vk: TEST probe: a stage library made again from the same cache by another thread (normal priority): longest call %.1f ms in the 20 calls BEFORE the read-out, %.1f ms in the %lld calls DURING it (read-out %.0f ms)\n",
               (double)g_pcprobe_before * 1000.0 / (double)fq.QuadPart, (double)g_pcprobe_max * 1000.0 / (double)fq.QuadPart, (long long)g_pcprobe_n, (double)(tk() - t0) * 1000.0 / (double)fq.QuadPart);
    }
    PcWrite *w = calloc(1, sizeof *w);
    w->data = data; w->n = n; w->marker = marker; w->where = where; w->one_call = one; w->prio = GetThreadPriority(GetCurrentThread()); w->t_get = tk() - t0;
    if (where == 1 && (g_pcw_thread = CreateThread(NULL, 0, pcw_main, w, 0, NULL)) != NULL) return;
    pcache_write(w); free(w);
}
static void pcache_save(void) { pcache_save_at(0, InterlockedExchange(&g_pcsave_want, 0)); }      /* the exit path (vkd_shutdown) */

/* ---------------------------------------------------------------- session 6: the shader container scan
 * The game keeps its Maxwell stages in "BNSH" containers (a file of their own, or embedded in an effect / shader-database
 * file) and creates a program from a variation only when something first draws with it: FUN_71000382a0 (13.0.4) takes the
 * six stage-code pointers of one variation's program and calls nvnProgramInitialize / nvnProgramSetShaders; its caller
 * FUN_710009c9e0 sets a container up either eagerly (every variation at once) or lazily (flag bit 0).
 * Layout, read from that code and checked against the memory of the running game (SSBU_VK_CSCAN_LOG=1 prints it):
 *   file header: "BNSH", byte-order mark 0xFEFF at +0x0C, offset of the file name at +0x10, offset of the first block at
 *                +0x16 (u16), file size at +0x1C;
 *   block "grsc": variation count at +0x1C (s32), pointer to the variation array at +0x20;
 *   variation (0x40 bytes): three program pointers (source / intermediate / binary) at the offsets the table the game keeps
 *                at *0x71052a32d8 names; a program holds its six stage-code pointers at the offsets of the table 0x7104470aa8;
 *   stage code: among its first words a pointer to the control section (magic 0x98761234) and one to the code section
 *                (magic 0x12345678), the two blocks nvnProgramSetShaders is given.
 * The pointers are absolute once the game has relocated the file; before that they are offsets from the file start: both
 * are accepted. The scan runs on the GUEST thread that hands over the first program of a container not seen before: every
 * variation becomes a background job (stages translated -> SPIR-V -> modules, as for a program handed over), and every
 * pair found gets the pipelines of the pass signatures other pairs of the SAME container were drawn with (now or in
 * earlier runs: pipes.bin), so a container's unseen variations are ready before the game first draws with them. */
typedef struct { uint64_t base, size, id; uint8_t head[32]; int nvar; uint64_t sigs; } Cont;
static Cont g_cont[1024];
static uint64_t g_cont_neg[1024];
static uint32_t g32(uint64_t a) { uint32_t v; memcpy(&v, (const void *)(uintptr_t)a, 4); return v; }
static uint64_t g64(uint64_t a) { uint64_t v; memcpy(&v, (const void *)(uintptr_t)a, 8); return v; }
static void cont_predict(PairRec *pr, int i) {     /* g_sh_lock held */
    if ((pr->sigs >> i & 1) || !D.has_vids) return;      /* V_novids: a signature holds the vertex layout of another pair */
    pr->sigs |= 1ull << i;
    PKey k = g_sig[i].k;
    k.vs = pr->vs->id; k.fs = pr->fs ? pr->fs->id : 0; k.sshade = pr->fs ? pr->sshade : 0;
    uint64_t h = fnv(0xcbf29ce484222325ULL, &k, sizeof k);
    if (pipe_find(&k, h)) return;
    Job *j = calloc(1, sizeof *j);
    j->kind = 1; j->pipe = pipe_new(&k, pr->vs, pr->fs, h, 0); j->pipe->predicted = 1;
    g_pred_made++; g_cs_pred++;
    job_push_bg(j);
}
static void cont_learn(PairRec *pr) {              /* g_sh_lock held: a pair of a container was drawn, or was just found by the scan */
    if (!pr->cont || !g_cpredict) return;
    Cont *c = &g_cont[pr->cont - 1];
    uint64_t fresh = pr->used & ~c->sigs;
    if (fresh) {
        c->sigs |= fresh;
        for (PairRec *q = g_pair_all; q; q = q->all) if (q->cont == pr->cont) for (int i = 0; i < g_nsig; i++) if (fresh >> i & 1) cont_predict(q, i);
    }
    for (int i = 0; i < g_nsig; i++) if (c->sigs >> i & 1) cont_predict(pr, i);
}
/* The container around a control section: the nearest "BNSH" header below it whose file size reaches it; 0 when none. */
/* Session 8: *neg_lo (when the search fails) = the lowest address for which this failure also holds: no header lies at a
 * step between it and `control`, and what lies below does not reach it. */
/* `budget` (ticks, 0 = none): the search gives up after that long, as a failure. Measured without it (runs s8a..s8d): the
 * search below ONE pool of the loading's last frames, where no header is found, took 346-407 ms on the render thread
 * (VirtualQuery over an area cut into very many regions, memory not touched before) = the frame of 362-441 ms at the
 * start of the fight. A search that finds its container takes 0.0-0.6 ms, 5.4 ms for the largest container seen. */
static LONG64 g_cs_gaveup;
static uint64_t cont_find(uint64_t control, uint64_t *size, uint64_t *neg_lo, LONG64 budget) {
    uint64_t step = g_cscan_step, a = control & ~(step - 1), stop = control > (g_cscan_reach << 20) ? control - (g_cscan_reach << 20) : 0x10000;
    LONG64 t0 = tk();
    unsigned nstep = 0;
    *neg_lo = 0;
    if ((control >> 28) == 0x710) return 0;        /* inside the game's own image (0x7100000000 + 256 MB): a program built into the exe, no container; the image is thousands of small regions for VirtualQuery (40 ms a search, measured) */
    for (int regions = 0; a >= stop && regions < 256; regions++) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery((const void *)(uintptr_t)a, &mi, sizeof mi) || mi.State != MEM_COMMIT || (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) break;
        uint64_t lo = (uint64_t)(uintptr_t)mi.BaseAddress;
        if (lo < stop) lo = stop;
        if (budget && tk() - t0 > budget) { InterlockedIncrement64(&g_cs_gaveup); *neg_lo = a + step; return 0; }
        for (; a >= lo; a -= step) {
            if (budget && (++nstep & 255) == 0 && tk() - t0 > budget) { InterlockedIncrement64(&g_cs_gaveup); *neg_lo = a + step; return 0; }
            if (g32(a) == 0x48534E42u && (g32(a + 0xC) & 0xffff) == 0xFEFFu) {
                uint64_t sz = g32(a + 0x1C);
                if (sz < 0x60 || control >= a + sz) { *neg_lo = a + (sz < step ? step : sz); return 0; }
                *size = sz;
                return a;
            }
        }
    }
    *neg_lo = a + step;
    return 0;
}
/* Session 8. A search that finds nothing reads up to 64 MB of the game's memory, one word per 4 KB: 5-8 ms, and 346 ms
 * once on cold memory (measured, run s8a). When the fighters enter, the game makes ten and more programs in ONE frame whose
 * variation lies in no container the search can find (frame 2029 of s8a: 10 searches of 7-8 ms = the 70 ms hitch), and the
 * old negative cache knew only the exact address. A failed search now leaves the INTERVAL it proved empty; an address in it
 * fails at once, an address up to 1 MB above it only has the steps in between looked at. The intervals are dropped when the
 * game lays a pool over a container's code (nvn_front_pool_made: new containers are announced that way) and after 600 frames. */
typedef struct { uint64_t lo, hi; long long frame; } NegIv;
static NegIv g_negiv[16];
static int g_negiv_i;
static LONG64 g_cs_neg_hit, g_cs_neg_ext, g_cs_search;
static int cont_range_empty(uint64_t above, uint64_t control) {      /* 1: readable and no header at a step in (above, control] */
    uint64_t step = g_cscan_step, a = control & ~(step - 1);
    while (a > above) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery((const void *)(uintptr_t)a, &mi, sizeof mi) || mi.State != MEM_COMMIT || (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return 0;
        uint64_t lo = (uint64_t)(uintptr_t)mi.BaseAddress;
        for (; a > above && a >= lo; a -= step) if (g32(a) == 0x48534E42u) return 0;
    }
    return 1;
}
static int cont_stage(uint64_t control, uint64_t data, SSrc *o) {      /* as nvnProgramSetShaders reads a stage (nvn_gl.c prog_set_shaders): 0 vertex, 1 fragment, 2 compute, -1 none, -2 a stage this back end does not take */
    static const int8_t stage_of_type[16] = {-1, 0, 3, 4, 2, 1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
    uint32_t ctl[8];
    memset(o, 0, sizeof *o);
    int len = (int)g32(control + 0x6f8);
    if (len <= 0 || len > (4 << 20)) return -1;
    memcpy(ctl, (const void *)(uintptr_t)(control + 0x6f0), 32);
    if (g32(control + 0x714) == 5) {
        o->stage = 5; o->code = (const uint8_t *)(uintptr_t)data; o->code_len = len;
        for (int k = 0; k < 3; k++) o->local[k] = g32(control + 0x748 + (uint64_t)k * 4);
        o->smem = g32(control + 0x754); o->lmem = g32(control + 0x758);
        if (ctl[3] && ctl[4]) { o->cdata = o->code + ctl[4]; o->cdata_size = ctl[3]; }
        return 2;
    }
    if (g32(data) != 0x12345678u) return -1;
    int s = stage_of_type[(g32(data + 0x30) >> 10) & 15];
    if (s < 0) return -1;
    if (s > 1) return -2;
    o->stage = s; o->code = (const uint8_t *)(uintptr_t)(data + 0x30); o->code_len = len;
    if (ctl[3] && ctl[4]) { o->cdata = o->code - 0x30 + ctl[4]; o->cdata_size = ctl[3]; }
    return s;
}
/* Walks the container at base (size bytes, all readable): one background job per variation. Returns the variation count;
 * `tag` = 1 + the container's index, for the pairs. */
/* obase (session 7): the container is a COPY at `base` of what lies at obase in the game's memory (walked on a worker, not
 * on the game's thread): a pointer into the original is moved into the copy. 0 = walked in place / a file. */
#define CW_RB(p) ((obase && (p) >= obase && (p) < obase + size) ? (p) - obase + base : (p))
#include "hostrt.h"                               /* GA(): the game's offset tables below are named by their 13.0.4 address */
/* 2026-12-08, "DRAWN BEFORE" (the shader builder's first group): the code hashes (VStage.hb) of every stage a draw on this
 * PC used, from pipes.bin (a pipeline key per new draw, its stages named by variant hash) and each variant's stage record
 * (.st holds hb). The builder makes those variations first: of a terrain's 170 material variations a few are drawn. */
#define USED_BITS 17
static uint64_t g_used[1 << USED_BITS];
static int g_nused;
static int used_has(uint64_t hb) {
    if (!hb || !g_nused) return 0;
    for (unsigned i = (unsigned)(hb * 0x9E3779B97F4A7C15ull >> (64 - USED_BITS)), n = 0; n < (1u << USED_BITS); i = (i + 1) & ((1u << USED_BITS) - 1), n++) { if (g_used[i] == hb) return 1; if (!g_used[i]) return 0; }
    return 0;
}
static void used_add(uint64_t hb) {
    if (!hb || g_nused >= (1 << USED_BITS) * 3 / 4) return;
    for (unsigned i = (unsigned)(hb * 0x9E3779B97F4A7C15ull >> (64 - USED_BITS));; i = (i + 1) & ((1u << USED_BITS) - 1)) { if (g_used[i] == hb) return; if (!g_used[i]) { g_used[i] = hb; g_nused++; return; } }
}
static int g_walk_filter, g_walk_bfile;            /* the builder thread only (no game runs in that process): 1 drawn variations only, 2 the others; the jobs' bfile */
static volatile LONG g_bld_left[PREP_MAX_FILES], g_bld_q[2], g_bld_d[2];      /* jobs of a file not done; jobs queued / done (small, giant) */
static FILE *g_hbdump;                             /* SPLAT_HB_INDEX: the index walk writes "file stage hb variation" lines */
static int cont_walk(uint64_t base, uint64_t size, int tag, int *njobs, uint64_t obase) {
    uint64_t end = base + size, blk = base + (g32(base + 0x14) >> 16), voff[3] = {0, 8, 0x10}, soff[6] = {8, 0x10, 0x18, 0x20, 0x28, 0x30};
    *njobs = 0;
    if (blk + 0x28 > end || g32(blk) != 0x63737267u) return -1;      /* "grsc" */
    int nvar = (int)g32(blk + 0x1C);
    uint64_t vars = g64(blk + 0x20);
    vars = CW_RB(vars);
    if (vars < size) vars += base;                 /* not relocated yet */
    if (nvar <= 0 || nvar > 200000 || vars < base || vars + (uint64_t)nvar * 0x40 > end) return -1;
    if (g_game_tables && GA(0x71052a32d8ull) && GA(0x7104470aa8ull)) {      /* the game's own offset tables (SSBU 13.0.4; other games: ga() = 0, the defaults); the defaults above are what they held when read */
        uint64_t t = g64(GA(0x71052a32d8ull));
        for (int i = 0; i < 3 && t; i++) { uint64_t v = g64(t + (uint64_t)i * 8); if (v < 0x40) voff[i] = v; }
        for (int i = 0; i < 6; i++) { uint64_t v = g64(GA(0x7104470aa8ull) + (uint64_t)i * 8); if (v && v < 0x70) soff[i] = v; }
    }
    for (int v = 0; v < nvar; v++) {
        SSrc s[3];
        int has[3] = {0, 0, 0}, bad = 0;
        for (int pi = 2; pi >= 0 && !has[0] && !has[2]; pi--) {      /* binary program first */
            uint64_t prog = g64(vars + (uint64_t)v * 0x40 + voff[pi]);
            prog = CW_RB(prog);
            if (prog && prog < size) prog += base;
            if (prog < base || prog + 0x70 > end) continue;
            for (int st = 0; st < 6; st++) {
                uint64_t code = g64(prog + soff[st]), control = 0, data = 0;
                code = CW_RB(code);
                if (code && code < size) code += base;
                if (code < base || code + 0x40 > end) continue;
                /* stage code: {u64 GPU address (the game fills it), control pointer, code pointer, u32 code size, u32 control size} */
                control = g64(code + 8); data = g64(code + 16);
                control = CW_RB(control); data = CW_RB(data);
                if (control && control < size) control += base;
                if (data && data < size) data += base;
                if (control < base || control + 0x760 > end || g32(control) != 0x98761234u) control = 0;
                if (data < base || data + 0x40 > end) data = 0;
                if (g_cscan_log && v == 0) { printf("nvn_vk_cscan:   variation 0 program %d stage slot %d: code struct at +%llx: %016llx %016llx %016llx %016llx | control +%llx, data +%llx\n", pi, st, (unsigned long long)(code - base),
                                                    (unsigned long long)g64(code), (unsigned long long)g64(code + 8), (unsigned long long)g64(code + 16), (unsigned long long)g64(code + 24), (unsigned long long)(control ? control - base : 0), (unsigned long long)(data ? data - base : 0)); }
                if (!control || !data) continue;
                SSrc one;
                int k = cont_stage(control, data, &one);
                if (k == -2) bad = 1;
                if (k < 0) continue;
                if ((uint64_t)(uintptr_t)one.code + (uint64_t)one.code_len > end || (one.cdata && ((uint64_t)(uintptr_t)one.cdata < base || (uint64_t)(uintptr_t)one.cdata + one.cdata_size > end))) continue;
                one.serial = -(v + 1);
                s[k] = one; has[k] = 1;
            }
        }
        if (bad || (!has[0] && !has[2])) continue;
        if (g_walk_filter) {                       /* 2026-12-08, the shader builder: a variation is "drawn" when all its stages were */
            int u = 1;
            for (int i = 0; i < 3; i++) if (has[i] && !used_has(ssrc_hb(&s[i]))) { u = 0; break; }
            if (u != (g_walk_filter == 1)) continue;
        }
        if (tag == -6) {                           /* Splat2nRecomp 2026-12-07: the plan only (the weight of the first-start list, for its screen) */
            for (int i = 0; i < 3; i++) if (has[i]) g_wt_plan += wt_new(0, ssrc_hb(&s[i]), s[i].code_len, s[i].stage);
            (*njobs)++;
            continue;
        }
        if (tag == -3) {                           /* session 10: the index only (which code belongs to which container file) */
            uint64_t hk[3] = {0, 0, 0};
            for (int i = 0; i < 3; i++) if (has[i]) { hk[i] = ssrc_hb(&s[i]); if (i < 2 && (!g_pix_lo || (uint64_t)(uintptr_t)s[i].code < g_pix_lo)) g_pix_lo = (uint64_t)(uintptr_t)s[i].code; }
            if (g_hbdump) for (int i = 0; i < 3; i++) if (has[i]) fprintf(g_hbdump, "%s %d %016llx %d\n", g_prep_file[g_pix_cur].name, s[i].stage, (unsigned long long)hk[i], v);      /* SPLAT_HB_INDEX (2026-12-23): every stage code of the store, to compare with what play compiled */
            pix_add(fnv(0xcbf29ce484222325ULL, hk, sizeof hk), g_pix_cur);      /* the key is the VARIATION (all its stages): single stage codes are shared by many containers (first attempt, run s10n3: one program announced a container, whose variations announced others: 40 files in four frames) */
            (*njobs)++;
            continue;
        }
        size_t need = 0;
        for (int i = 0; i < 3; i++) if (has[i]) need += (size_t)s[i].code_len + s[i].cdata_size + 16;
        Job *j = calloc(1, sizeof *j + need);
        uint8_t *d = j->data;
        j->cont = tag < 0 ? 0 : tag;               /* tag -1 / -2 (session 10): a container of the preparation, read from the game's data: no pair bookkeeping, its own queue (-1 made into memory, -2 into the cache only); -4: a container file announced from the index (background queue, as the scan's) */
        j->prep = tag == -4 ? 3 : tag == -5 ? 2 : tag < 0 ? -tag : 0;      /* -5 (Splat2nRecomp area mode): into the cache only, on the background queue (ahead of the preparation's) */
        j->bfile = g_walk_bfile;
        if (tag == -1 || tag == -2 || tag == -5) j->vlf = vl_file();      /* E056 */
        for (int i = 0; i < 3; i++) if (has[i]) job_copy_src(j, &d, i, &s[i]);
        if (tag >= 0) InterlockedAdd64(&g_cs_bytes, (LONG64)need);
        EnterCriticalSection(&g_sh_lock);
        if (holdlog_on() && !g_offline) for (int i = 0; i < 2; i++) if (has[i]) ho_note(ssrc_hb(&s[i]), tag < 0 ? 2 : 1);
        if (tag == -5) { InterlockedIncrement64(&g_area_pending); InterlockedIncrement64(&g_area_queued_all); }      /* the area hold waits for it */
        int giant = 0;
        if (tag == -5 || tag == -2) {              /* Splat2nRecomp 2026-12-07: the job's weight; a job with a new giant stage waits on the giant queue */
            for (int i = 0; i < 3; i++) if (has[i]) { LONG64 w = wt_new(1, ssrc_hb(&s[i]), s[i].code_len, s[i].stage); j->wt += w; if (w > 0 && area_on() && prep_big() > 0 && s[i].code_len > prep_big()) giant = 1; }      /* 2026-12-08: w > 0, not > 100: a .var record is written BEFORE the driver compile, so a giant killed by a builder restart came back "small" and 12 workers compiled giants at once (19-22 GB, a restart loop) */
            InterlockedAdd64(&g_wt_queued, j->wt);
        }
        if (j->bfile) { InterlockedIncrement(&g_bld_left[(j->bfile - 1) & 0xffff]); InterlockedIncrement(&g_bld_q[giant]); }
        if (giant) {
            j->gfrom = tag == -2 ? 2 : 1; j->next = NULL;
            if (j->gfrom == 2) g_pq_queued++; else g_bq_queued++;
            if (g_gq_tail) g_gq_tail->next = j; else g_gq_head = j;
            g_gq_tail = j;
            WakeConditionVariable(&g_jq_cv);
        }
        else if (tag < 0 && tag != -4 && tag != -5) job_push_prep(j); else job_push_bg(j);
        LeaveCriticalSection(&g_sh_lock);
        (*njobs)++;
    }
    return nvar;
}
/* GUEST thread, nvnProgramSetShaders (front end), once per stage handed over: `control` = the guest address of its control
 * section. A container not met before is scanned whole. */
void nvn_vk_container_seen(uint64_t control, uint64_t prog) {
    if (!control || !prog) return;
    int scan = g_cscan && g_m4_on;                 /* Splat2nRecomp area mode: only the index lookup of a pool below, no header search */
    if (!scan && !(area_on() && control == prog && g_pix_ready)) return;
    if (g_cscan_log) { static LONG nl; if (InterlockedIncrement(&nl) <= 6) { printf("nvn_vk_cscan: control %llx, variation program %llx:", (unsigned long long)control, (unsigned long long)prog); for (int i = 0; i < 16; i++) printf(" %llx", (unsigned long long)g64(prog + (uint64_t)i * 8)); printf("\n"); } }
    int from_pool = control == prog;               /* nvn_front_pool_made: a container's code section was given a pool */
    control = prog;                                /* the address the container is looked for around */
    if (from_pool && g_pix_ready) {                /* session 10: the pool's first code, looked up in the index of the game's containers: no header search needed */
        MEMORY_BASIC_INFORMATION mi;
        if (VirtualQuery((const void *)(uintptr_t)control, &mi, sizeof mi) && mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) && control + 0x30 + 1024 <= (uint64_t)(uintptr_t)mi.BaseAddress + mi.RegionSize) {
            uint64_t k = fnv(0xcbf29ce484222325ULL, (const void *)(uintptr_t)(control + 0x30), 1024);
            int hit = 0;
            for (int f = 0; f < PREP_MAX_FILES; f++) if (g_pix_pool[f] == k && k) {
                hit = 1;
                if (g_pix_announced[f]) continue;
                Job *j = calloc(1, sizeof *j);
                j->kind = 8; j->cont = f;
                EnterCriticalSection(&g_sh_lock);
                job_push(j);
                LeaveCriticalSection(&g_sh_lock);
            }
            InterlockedIncrement64(hit ? &g_pix_pool_hit : &g_pix_pool_miss);
            if (hit) return;
            {   /* session 11: which pools the index does not know (first 12) */
                static LONG nl;
                if (InterlockedIncrement(&nl) <= 12) {
                    const uint8_t *b = (const uint8_t *)(uintptr_t)control;
                    printf("nvn_vk_prep: pool at %llx NOT in the index (frame %lld, %s): region of %llu KB from %llx; first words %02x%02x%02x%02x %02x%02x%02x%02x, at +0x30: %02x%02x%02x%02x %02x%02x%02x%02x\n", (unsigned long long)control, (long long)nvn_front_frame_next(), g_in_fight ? "IN A FIGHT" : "no fight",
                           (unsigned long long)(mi.RegionSize >> 10), (unsigned long long)(uintptr_t)mi.BaseAddress, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[0x30], b[0x31], b[0x32], b[0x33], b[0x34], b[0x35], b[0x36], b[0x37]);
                }
            }
        }
    }
    if (!scan) return;                             /* area mode without the container scan: a pool the index does not know is left to the draws */
    unsigned ns = (unsigned)((control * 0x9E3779B97F4A7C15ull) >> 54);
    static int negiv_on = -1;
    if (negiv_on < 0) negiv_on = !(getenv("SSBU_VK_CSCAN_NEGIV") && !atoi(getenv("SSBU_VK_CSCAN_NEGIV")));      /* =0: every address searched, as before session 8 */
    long long frame = nvn_front_frame_next();
    int ext = -1;
    uint64_t ext_hi = 0;
    /* PR #29 (the fault fix only): a remembered container whose range holds `control` is still there when its first 32 bytes
     * are. The game may have given that memory back since (nn::os::FreeMemoryPages): the plain memcmp of its head then
     * faulted on a game thread (TaskWorker2, after about 10 minutes of play). The head is now read with ReadProcessMemory
     * (memory given back = a failed call, not a fault; as sweep_main) and OUTSIDE g_sh_lock: no VirtualQuery and no system
     * call while the workers and the render thread may be waiting on the lock. An entry is dropped only if it was not changed
     * meanwhile. */
    for (int from = 0;;) {
        int hit = -1;
        uint64_t cbase = 0, csize = 0;
        uint8_t head[32], now[32];
        SIZE_T got = 0;
        EnterCriticalSection(&g_sh_lock);
        for (int i = from; i < g_ncont; i++) if (control - g_cont[i].base < g_cont[i].size) { hit = i; cbase = g_cont[i].base; csize = g_cont[i].size; memcpy(head, g_cont[i].head, 32); break; }
        LeaveCriticalSection(&g_sh_lock);
        if (hit < 0) break;
        if (ReadProcessMemory(GetCurrentProcess(), (const void *)(uintptr_t)cbase, now, 32, &got) && got == 32 && !memcmp(head, now, 32)) return;
        EnterCriticalSection(&g_sh_lock);
        if (g_cont[hit].base == cbase && g_cont[hit].size == csize && !memcmp(g_cont[hit].head, head, 32)) g_cont[hit].size = 0;      /* the memory holds something else now, or was given back */
        LeaveCriticalSection(&g_sh_lock);
        from = hit + 1;
    }
    EnterCriticalSection(&g_sh_lock);
    if (g_cont_neg[ns] == control) { LeaveCriticalSection(&g_sh_lock); return; }
    /* Session 10: near a fight a program handed over is NOT searched for its container when the index of the game's
     * containers exists. PINNED (runs s10ip Intel, s10n5 NVIDIA): the main thread's 100-300 ms inside nvnProgramSetShadersExt
     * in fight frames were this search (27-272 ms a call, "search" part of the nvn_setsh line; its 10 ms budget is only
     * looked at every 256 steps and a step can be a page fault on memory the system had trimmed). The index names the
     * container from the program's variation instead (job_prog), and its stages are in the cache from the preparation. */
    if (!from_pool && g_pix_ready && fight_recent()) { g_cs_skipped++; LeaveCriticalSection(&g_sh_lock); return; }
    if (from_pool) memset(g_negiv, 0, sizeof g_negiv);
    else if (negiv_on) for (int i = 0; i < 16; i++) {
        NegIv *v = &g_negiv[i];
        if (!v->hi || frame - v->frame >= 600) continue;
        if (control >= v->lo && control <= v->hi) { g_cs_neg_hit++; LeaveCriticalSection(&g_sh_lock); return; }
        if (control > v->hi && control - v->hi <= (1u << 20)) { ext = i; ext_hi = v->hi; }
    }
    LeaveCriticalSection(&g_sh_lock);
    LONG64 t0 = tk();
    if (ext >= 0 && cont_range_empty(ext_hi, control)) {      /* nothing new between the proved interval and this address: the same failure */
        EnterCriticalSection(&g_sh_lock);
        if (g_negiv[ext].hi == ext_hi) g_negiv[ext].hi = control;
        g_cs_neg_ext++;
        LeaveCriticalSection(&g_sh_lock);
        nvn_setsh_part[2] += tk() - t0; InterlockedAdd64(&g_cs_tk, tk() - t0);
        return;
    }
    uint64_t size = 0, neg_lo = 0, base = 0;
    {   /* the budget: 10 ms; 20 ms for a pool outside a fight (loading). SSBU_VK_CSCAN_BUDGET=<ms> (0 = none, as before session 8) */
        static int bms = -1; static LONG64 fqq;
        if (bms < 0) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); fqq = f.QuadPart; bms = getenv("SSBU_VK_CSCAN_BUDGET") ? atoi(getenv("SSBU_VK_CSCAN_BUDGET")) : 10; }
        base = cont_find(control, &size, &neg_lo, (LONG64)bms * (from_pool && !fight_recent() ? 2 : 1) * fqq / 1000);
    }
    InterlockedIncrement64(&g_cs_search);
    nvn_setsh_part[2] += tk() - t0;
    if (g_cscan_log && (control >> 28) != 0x710) {
        static LONG nl, nl2;
        LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
        double ms = (double)(tk() - t0) * 1000.0 / (double)fq.QuadPart;
        if (InterlockedIncrement(&nl) <= 40 || (ms > 2.0 && InterlockedIncrement(&nl2) <= 200)) { printf("nvn_vk_cscan: frame %lld: control %llx -> container %llx (%llu KB), %.1f ms%s\n", frame, (unsigned long long)control, (unsigned long long)base, (unsigned long long)(size >> 10), ms, from_pool ? " (pool)" : ""); fflush(stdout); }
    }
    if (!base) {
        EnterCriticalSection(&g_sh_lock);
        g_cont_neg[ns] = control;
        if (neg_lo && !from_pool) { NegIv *v = &g_negiv[g_negiv_i++ & 15]; v->lo = neg_lo < control ? neg_lo : control; v->hi = control; v->frame = frame; }
        LeaveCriticalSection(&g_sh_lock);
        InterlockedAdd64(&g_cs_tk, tk() - t0);
        return;
    }
    uint64_t id = fnv(0xcbf29ce484222325ULL, (const void *)(uintptr_t)base, 32);
    {   uint32_t no = g32(base + 0x10);            /* the file name */
        if (no && no + 2 < size) id = fnv(id, (const void *)(uintptr_t)(base + no), strnlen((const char *)(uintptr_t)(base + no), (size_t)(size - no) < 96 ? (size_t)(size - no) : 96)); }
    int idx = -1, known = 0;
    EnterCriticalSection(&g_sh_lock);
    for (int i = 0; i < g_ncont; i++) if (g_cont[i].id == id) { idx = i; known = g_cont[i].size != 0 || g_cont[i].nvar > 0; if (g_cont[i].base == base && g_cont[i].size) { LeaveCriticalSection(&g_sh_lock); return; } }
    if (idx < 0 && g_ncont < 1024) { idx = g_ncont++; memset(&g_cont[idx], 0, sizeof g_cont[idx]); g_cont[idx].id = id; }
    if (idx >= 0) { g_cont[idx].base = base; g_cont[idx].size = size; memcpy(g_cont[idx].head, (const void *)(uintptr_t)base, 32); }
    LeaveCriticalSection(&g_sh_lock);
    if (idx < 0 || known) return;                  /* the same file loaded again at another address: its pairs are known */
    if (!(getenv("SSBU_VK_CSCAN_INLINE") && atoi(getenv("SSBU_VK_CSCAN_INLINE")))) {
        /* Session 7: the walk (hashing and copying every variation: 20-70 ms for a fighter's effect container, measured as
         * "main: graphics call: nvnProgramSetShadersExt" in the frames where the fighters enter, runs s7fn2 / s7fi2 / s7gn2)
         * is done by a worker on a COPY of the container; the game's thread only pays the copy. SSBU_VK_CSCAN_INLINE=1 = as before. */
        Job *j = calloc(1, sizeof *j);
        void *copy = malloc((size_t)size);
        if (j && copy) {
            LONG64 tc = tk();
            memcpy(copy, (const void *)(uintptr_t)base, (size_t)size);
            nvn_setsh_part[3] += tk() - tc;
            j->kind = 4; j->cont = idx + 1; j->cbase = (uint64_t)(uintptr_t)copy; j->csize = size; j->cobase = base;
            g_cont[idx].nvar = 1;
            InterlockedIncrement64(&g_cs_scans); InterlockedAdd64(&g_cs_tk, tk() - t0);
            EnterCriticalSection(&g_sh_lock);
            job_push(j);
            LeaveCriticalSection(&g_sh_lock);
            return;
        }
        free(j); free(copy);
    }
    int njobs = 0, nvar = cont_walk(base, size, idx + 1, &njobs, 0);
    g_cont[idx].nvar = nvar > 0 ? nvar : 1;
    InterlockedIncrement64(&g_cs_scans); InterlockedAdd64(&g_cs_vars, nvar > 0 ? nvar : 0); InterlockedAdd64(&g_cs_jobs, njobs); InterlockedAdd64(&g_cs_tk, tk() - t0);
    if (g_cscan_log || nvar < 0) {
        uint32_t no = g32(base + 0x10);
        char name[64] = "";
        if (no && no + 2 < size) snprintf(name, sizeof name, "%.60s", (const char *)(uintptr_t)(base + no));
        printf("nvn_vk_cscan: container #%d \"%s\" at %llx, %llu KB, %d variations, %d queued (frame %lld, %s)%s\n", idx, name, (unsigned long long)base, (unsigned long long)(size >> 10), nvar, njobs, nvn_front_frame_next(),
               g_in_fight ? "IN A FIGHT" : "no fight", nvar < 0 ? ": NOT UNDERSTOOD (no grsc block or variation array out of the file)" : "");
        fflush(stdout);
    }
}
/* ---------------------------------------------------------------- Session 10: the PREPARATION, in the game, in the background
 * Whether a stage is ready must not depend on WHEN the game hands its container over (session 9: every hold left in a fight
 * came from one container handed over about 300 frames into the fight). With a library per stage (SSBU_VK_GPL=2) a stage
 * needs no partner and no pass, so every stage of every container of the game's data can be made ahead: this thread reads the
 * containers (the folder tools_vk/bnsh_extract.py writes from data.arc: ..\cache\vk_containers, or SSBU_VK_CONTAINERS), largest
 * first (the largest is the effect container every fight of the test hands over at "GO"), and queues each variation on g_pq.
 * The workers make stage + module + library exactly as for a program the game hands over, keyed by the same code hash, so
 * when the game does hand the container over every stage is found made. Workers on this queue run below normal priority
 * (lowest, and at most g_prep_fight_cap of them, in a fight); the game's own work always goes first; nobody waits for it.
 * At the end the driver's pipeline cache is written, so a later start pays file reads and cache hits only.
 * SSBU_VK_PREP=0 off, =1 on also without libraries (stages only); SSBU_VK_PREP_FIGHT=<n> workers in a fight (0 = pause). */
#include <psapi.h>
static int g_prep_nfiles, g_prep_read, g_prep_bad;
static LONG64 g_prep_t0, g_prep_t1, g_prep_vars, g_prep_fight_frames;
static HANDLE g_prep_thread;
static char g_prep_marker[240];
static int g_prep_marked;
static int g_prep_loadall;                          /* shader_load = start on a marked start: every container into memory before the first frame */
static void pcache_save(void);
static volatile int g_store_pct;
#include "nvn_vk_store.c"                          /* session 11: the container store made by the host from data.arc */
/* Splat2nRecomp 2026-12-06, the debug screen: the container's own name (BNSH +0x10, e.g. the model it belongs to) as the file
 * being read; with SPLAT_PREP_DEBUG on (default) a log line BEFORE the walk, so a crash's last line names the file. */
static void pdbg_file(const uint8_t *buf, size_t n, int i, const char *what) {
    uint32_t no = *(const uint32_t *)(buf + 0x10);
    char nm[48] = "";
    if (no && no + 40 < n) snprintf(nm, sizeof nm, "%.40s", (const char *)buf + no);
    for (char *p = nm; *p; p++) if ((unsigned char)*p < 32) { *p = 0; break; }
    snprintf(g_pdbg_file, sizeof g_pdbg_file, "%s", nm[0] ? nm : g_prep_file[i].name);
    if (pdbg_on()) { printf("nvn_vk_prep_dbg: %s file %d of %d: %s (%s, %u KB)\n", what, i + 1, g_prep_nfiles, g_prep_file[i].name, nm, (unsigned)(n >> 10)); fflush(stdout); }
}
/* Splat2nRecomp 2026-12-06, area mode trigger: Splatoon 2 lays ONE big pool over all its shader code (run 3: 2 pools in the
 * whole run, neither a container), so the pool hook cannot tell which model loaded. The game's FILE OPENS can: the store's
 * sources.txt says which game file holds which container ("<file>.bnsh\t<path under the mount>"); hle_fs.c calls
 * area_file_opened for every file opened for reading, and the containers of that file are queued (job kind 8, a worker
 * runs pix_announce). Opens before the lists are loaded wait in a small buffer. */
typedef struct { uint64_t ph; int file; } AreaSrc;
static AreaSrc *g_asrc;
static int g_nasrc;
static volatile LONG g_area_ready;
static uint64_t g_area_pend[1024];
static LONG g_area_npend;
static uint64_t area_path_hash(const char *p) {     /* the path after its mount ("content:/"), lower case, '\' = '/' */
    const char *m = strstr(p, ":/");
    if (m) p = m + 2;
    while (*p == '/') p++;
    uint64_t h = 0xcbf29ce484222325ULL;
    for (; *p; p++) { unsigned char ch = (unsigned char)*p; if (ch >= 'A' && ch <= 'Z') ch += 32; if (ch == '\\') ch = '/'; h = (h ^ ch) * 0x100000001b3ULL; }
    return h ? h : 1;
}
static int asrc_cmp(const void *a, const void *b) { const AreaSrc *x = a, *y = b; return x->ph < y->ph ? -1 : x->ph > y->ph; }
typedef struct { uint64_t ph; int mode; } PackTrig;      /* Splat2nRecomp 2026-12-07: a game file that starts a mode pack (pack_<mode>_triggers.txt) */
static PackTrig *g_ptrig;
static int g_nptrig;
static const char *const g_pack_names[3] = {"", "HERO MODE", "OCTO EXPANSION"};
static void pack_queue(int m) {                    /* any thread: every container of mode pack m (1 hero, 2 octo) not prepared yet, all at once */
    if (m < 1 || m > 2 || InterlockedExchange(&g_pack_queued[m], 1)) return;
    int n = 0, had = 0;
    for (int f = 0; f < g_prep_nfiles; f++) {
        if (!(g_prep_file[f].pack & (2 << (m - 1)))) continue;
        if (g_pix_announced[f] || g_prep_file[f].done || g_prep_file[f].common) { had++; continue; }
        if (!n) { g_pack_title = g_pack_names[m]; InterlockedExchange(&g_pack_active, 1); }
        InterlockedIncrement(&g_ann_left);
        InterlockedIncrement64(&g_area_pending); InterlockedIncrement64(&g_area_queued_all);
        Job *j = calloc(1, sizeof *j);
        j->kind = 8; j->cont = f;
        EnterCriticalSection(&g_sh_lock);
        job_push(j);
        LeaveCriticalSection(&g_sh_lock);
        n++;
    }
    printf("nvn_vk_pack: %s pack started at frame %lld: %d containers queued, %d prepared already%s\n", g_pack_names[m], (long long)nvn_front_frame_next(), n, had, n ? " (the hold screen shows until they are made)" : ": nothing to do");
    fflush(stdout);
}
static void area_queue(uint64_t ph) {               /* any thread */
    {   int lo = 0, hi = g_nptrig;                 /* a mode pack's trigger file */
        while (lo < hi) { int mid = (lo + hi) / 2; if (g_ptrig[mid].ph < ph) lo = mid + 1; else hi = mid; }
        if (lo < g_nptrig && g_ptrig[lo].ph == ph) pack_queue(g_ptrig[lo].mode);
    }
    int lo = 0, hi = g_nasrc;
    while (lo < hi) { int mid = (lo + hi) / 2; if (g_asrc[mid].ph < ph) lo = mid + 1; else hi = mid; }
    for (int i = lo; i < g_nasrc && g_asrc[i].ph == ph; i++) {
        int f = g_asrc[i].file;
        if (g_pix_announced[f] || g_prep_file[f].done || g_prep_file[f].common) continue;
        InterlockedIncrement64(&g_area_hits);
        InterlockedIncrement(&g_ann_left);
        InterlockedIncrement64(&g_area_pending); InterlockedIncrement64(&g_area_queued_all);      /* the announcement itself (lowered when its worker is done) */
        Job *j = calloc(1, sizeof *j);
        j->kind = 8; j->cont = f;
        EnterCriticalSection(&g_sh_lock);
        job_push(j);
        LeaveCriticalSection(&g_sh_lock);
    }
}
static void area_file_opened(const char *gp) {      /* hle_fs.c, the game's thread */
    uint64_t ph = area_path_hash(gp);
    InterlockedIncrement64(&g_area_opens);
    if (!g_area_ready) { LONG n = InterlockedIncrement(&g_area_npend) - 1; if (n < 1024) g_area_pend[n] = ph; return; }
    area_queue(ph);
}
/* 2026-12-07 (user: "the shader loading should EXTEND the existing loading screens, not add its own"): the render thread,
 * about to compile a stage library for a draw while work of a newly loaded area is still running, waits for that work
 * first. The game's own loading screen keeps animating while nothing is missing; only a draw that needs a missing stage
 * waits, and the picture on screen meanwhile is the game's last one (its loading screen). SPLAT_AREA_HOLD=0: no wait. */
static LONG64 g_area_dw_n, g_area_dw_tk;
static void area_draw_wait(void) {
    static int mode = -1;
    if (!area_on() || g_area_pending <= 0) return;
    if (mode < 0) mode = getenv("SPLAT_AREA_HOLD") ? atoi(getenv("SPLAT_AREA_HOLD")) : 1;
    if (!mode) return;
    extern volatile LONG g_display_close;
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    LONG64 t0 = tk(), p0 = g_area_pending;
    g_prep_urgent = 1; WakeAllConditionVariable(&g_jq_cv);
    while (g_area_pending > 0 && !g_m4_quit && !g_display_close && tk() - t0 < 600 * fq.QuadPart) Sleep(5);
    g_prep_urgent = 0;
    if (g_area_pending <= 0 && tk() - t0 > fq.QuadPart / 5 && InterlockedExchange(&g_area_save_want, 0)) pcache_save_at(1, 0);      /* the deferred cache save, only after a real wait (the loading picture stays up anyway) */
    LONG64 dt = tk() - t0;
    g_area_dw_n++; g_area_dw_tk += dt;
    if (dt * 10 > fq.QuadPart) { printf("nvn_vk_area: frame %lld: a draw waited %.1f s for %lld jobs of newly loaded containers (the game's last picture stays up)%s\n", (long long)nvn_front_frame_next(), (double)dt / (double)fq.QuadPart, (long long)p0, g_area_pending > 0 ? ": GAVE UP (600 s, or the window closed)" : ""); fflush(stdout); }
}
static void area_load_sources(const char *dir) {    /* the preparation thread, after the file list and area_done.txt */
    char path[400], ln[600];
    snprintf(path, sizeof path, "%s/sources.txt", dir);
    FILE *sf = fopen(path, "rb");
    int cap = 0;
    while (sf && fgets(ln, sizeof ln, sf)) {
        ln[strcspn(ln, "\r\n")] = 0;
        char *tab = strchr(ln, '\t');
        if (!tab) continue;
        *tab = 0;
        int f = -1;
        for (int i = 0; i < g_prep_nfiles; i++) if (!strcmp(ln, g_prep_file[i].name)) { f = i; break; }
        if (f < 0) continue;
        if (g_nasrc == cap) { cap = cap ? cap * 2 : 4096; g_asrc = realloc(g_asrc, (size_t)cap * sizeof *g_asrc); }
        g_asrc[g_nasrc].ph = area_path_hash(tab + 1); g_asrc[g_nasrc].file = f; g_nasrc++;
    }
    if (sf) fclose(sf);
    if (g_nasrc) qsort(g_asrc, (size_t)g_nasrc, sizeof *g_asrc, asrc_cmp);
    {   static const char *const pm[3] = {"", "hero", "octo"};      /* Splat2nRecomp 2026-12-07: the mode packs and their triggers */
        int np[3] = {0, 0, 0}, nt = 0, tcap = 0;
        for (int m = 1; m <= 2; m++) {
            snprintf(path, sizeof path, "%s/pack_%s.txt", dir, pm[m]);
            FILE *pf = fopen(path, "rb");
            while (pf && fgets(ln, sizeof ln, pf)) { ln[strcspn(ln, "\r\n")] = 0; for (int i = 0; i < g_prep_nfiles; i++) if (!strcmp(ln, g_prep_file[i].name)) { g_prep_file[i].pack |= (uint8_t)(2 << (m - 1)); np[m]++; break; } }
            if (pf) fclose(pf);
            snprintf(path, sizeof path, "%s/pack_%s_triggers.txt", dir, pm[m]);
            pf = fopen(path, "rb");
            while (pf && fgets(ln, sizeof ln, pf)) {
                ln[strcspn(ln, "\r\n")] = 0;
                if (!ln[0]) continue;
                if (g_nptrig == tcap) { tcap = tcap ? tcap * 2 : 256; g_ptrig = realloc(g_ptrig, (size_t)tcap * sizeof *g_ptrig); }
                g_ptrig[g_nptrig].ph = area_path_hash(ln); g_ptrig[g_nptrig].mode = m; g_nptrig++; nt++;
            }
            if (pf) fclose(pf);
        }
        if (g_nptrig) qsort(g_ptrig, (size_t)g_nptrig, sizeof *g_ptrig, asrc_cmp);      /* same layout as AreaSrc: ph first */
        printf("nvn_vk_pack: Hero Mode pack %d containers, Octo Expansion pack %d containers, %d trigger files%s\n", np[1], np[2], nt, nt ? "" : " (NO pack_*.txt: run tools/52_mode_packs.py; areas are prepared at their loading only)");
    }
    InterlockedExchange(&g_area_ready, 1);
    LONG np = InterlockedExchange(&g_area_npend, 1 << 30);      /* later opens no longer go to the buffer (g_area_ready is set) */
    for (LONG i = 0; i < np && i < 1024; i++) area_queue(g_area_pend[i]);
    printf("nvn_vk_prep: AREA MODE: %d (container, game file) pairs from %s; %ld files opened before the list was ready were looked up now\n", g_nasrc, sf ? "sources.txt" : "NO sources.txt: no container is prepared at its loading", (long)(np < 1024 ? np : 1024));
}
/* ---------------------------------------------------------------- 2026-12-08, the BACKGROUND SHADER BUILDER
 * User (2026-12-07): "compile shaders in the launcher / save menu as a background process, choosing shader groups, stop /
 * resume"; and "do the variations the game really draws first". The save picker starts this exe a second time with
 * SPLAT_SHADER_BUILDER=<mask> (bit 0 drawn before, 1 game start, 2 Hero Mode, 3 Octo Expansion, 4 multiplayer & other modes) and SPLAT_BLD_SHM=<name>
 * (runtime/shader_builder.h). That process has a hidden window and the device but no game: prep_main loads the store's
 * lists and hands over to bld_main, which queues (1) every DRAWN variation (all of its stages in g_used, from pipes.bin)
 * of every container not finished yet, then (2) the rest of the chosen groups' containers, as area-mode jobs (tag -5:
 * into the pipeline cache only; giants on their own queue first). The pipeline cache is saved every few minutes, at a
 * pause and at a stop; a container is listed as finished (area_done.txt: whole; builder_done.txt "u": its drawn ones)
 * only after a save that holds it. The game reads area_done.txt at its start and skips those containers; a finished
 * game-start group also writes the preparation's marker (no first-start screen). */
static int g_bld_v = -1;
static int bld_on(void) { if (g_bld_v < 0) { const char *e = getenv("SPLAT_SHADER_BUILDER"); g_bld_v = e && atoi(e) > 0 ? atoi(e) & 31 : 0; } return g_bld_v; }
static SbShared *g_sb, g_sb_local;
static uint8_t g_bld_grp[PREP_MAX_FILES];          /* 1 game start (pack_start / common), 2 Hero Mode, 3 Octo Expansion, 0 none */
static uint8_t g_bld_udone[PREP_MAX_FILES];        /* its drawn variations are made (builder_done.txt "u", or this run) */
static uint8_t g_bld_need[PREP_MAX_FILES];         /* passes this run: 1 drawn, 2 the rest (filter: all when no drawn pass is due) */
static uint8_t g_bld_walked[PREP_MAX_FILES];       /* passes queued whole */
static uint8_t g_bld_fin[PREP_MAX_FILES];          /* passes whose jobs are all done */
static uint8_t g_bld_listed[PREP_MAX_FILES];       /* passes written to the lists (after a save) */
static volatile LONG64 g_bld_wdone[SB_NGROUP];
static LONG64 g_bld_wtot[SB_NGROUP];
static uint8_t g_bld_hasu[PREP_MAX_FILES];         /* the plan found drawn variations in it (this run) */
static int g_bld_u0;                               /* containers whose drawn variations earlier runs made ("u" lines) */
static void bld_job_done(int bf, LONG64 wt, int giant) {
    int f = (bf - 1) & 0xffff, g = (bf - 1) >> 16;
    if (g >= 0 && g < SB_NGROUP) InterlockedAdd64(&g_bld_wdone[g], wt);
    InterlockedIncrement(&g_bld_d[giant ? 1 : 0]);
    if (f < PREP_MAX_FILES) InterlockedDecrement(&g_bld_left[f]);
}
static void bld_status(int state, const char *line);
static void bld_used_load(void) {                  /* pipes.bin -> the stages' records -> their code hashes */
    FILE *fp = fopen(vkc_file(VK_PIPES_BIN), "rb");
    if (!fp) { printf("nvn_vk_bld: no %s: nothing was drawn on this PC yet, no \"drawn before\" list\n", VK_PIPES_BIN); return; }
    static uint64_t seen[1 << 16][2];              /* variant hashes read already (stage 0 / 1) */
    PipeRec r;
    long long n = 0, miss = 0;
    _fseeki64(fp, 0, SEEK_END); long long all = _ftelli64(fp) / (long long)sizeof r; _fseeki64(fp, 0, SEEK_SET);
    while (fread(&r, 1, sizeof r, fp) == sizeof r) {
        if (r.magic != PIPEREC_MAGIC || r.compute) continue;
        n++;
        if ((n & 255) == 0) {                      /* the menu shows it (a stage record read per new stage: ~1-2 min on a big pipes.bin) */
            char ln[160]; snprintf(ln, sizeof ln, "Reading the shaders drawn before: %lld of %lld, %d found", n, all, g_nused);
            bld_status(SB_READING, ln);
            if (g_sb->cmd == SB_STOP) { printf("nvn_vk_bld: stopped while reading the drawn list (nothing made)\n"); fflush(stdout); ExitProcess(0); }
        }
        for (int s = 0; s < 2; s++) {
            uint64_t vh = s ? r.fs_h : r.vs_h;
            if (!vh) continue;
            unsigned i = (unsigned)(vh * 0x9E3779B97F4A7C15ull >> 48), k = 0;
            while (k < (1u << 16) && seen[i][s] && seen[i][s] != vh) { i = (i + 1) & 0xffff; k++; }
            if (k == (1u << 16) || seen[i][s] == vh) continue;
            seen[i][s] = vh;
            StageRec sr;
            if (stage_rec_read(s, vh, &sr)) used_add(sr.hb); else miss++;
        }
    }
    fclose(fp);
    printf("nvn_vk_bld: \"drawn before\": %lld pipelines in %s, %d distinct stage codes drawn (%lld stage records missing)\n", n, VK_PIPES_BIN, g_nused, miss);
    /* 2026-12-27 (E091): a new PC has the seed list but none of its stage records yet: the shipped code hashes
     * (drawn_hb.bin, tools/87_seed_hb.py) stand in, so the drawn variations are made first here too */
    FILE *hf = fopen(vkc_file("drawn_hb.bin"), "rb");
    char hm[8]; uint32_t hn = 0; int before = g_nused;
    if (hf && fread(hm, 1, 8, hf) == 8 && !memcmp(hm, "SPDRHB01", 8) && fread(&hn, 4, 1, hf) == 1) {
        uint64_t hb;
        for (uint32_t i = 0; i < hn && fread(&hb, 8, 1, hf) == 1; i++) used_add(hb);
        printf("nvn_vk_bld: \"drawn before\": %d more stage codes from the seed's drawn_hb.bin (%u listed)\n", g_nused - before, hn);
    }
    if (hf) fclose(hf);
}
static int bld_read(int f, uint8_t **raw) {        /* the container file into memory (the caller frees *raw); 0 = cannot */
    char path[400];
    snprintf(path, sizeof path, "%s/%s", g_prep_dir, g_prep_file[f].name);
    FILE *fp = fopen(path, "rb");
    size_t n = g_prep_file[f].size;
    *raw = NULL;
    if (!fp) return 0;
    uint8_t *r = n >= 0x60 ? malloc(n + 128) : NULL;
    int ok = r && fread(r + 16, 1, n, fp) == n && g32((uint64_t)(uintptr_t)(r + 16)) == 0x48534E42u;
    fclose(fp);
    if (!ok) { free(r); return 0; }
    *raw = r;
    return 1;
}
static double bld_secs(LONG64 t0) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return (double)(tk() - t0) / (double)f.QuadPart; }
static LONG64 g_bld_t_work;                        /* the queue pass began (rate) */
/* user 2026-12-08: "stopped and saved, came back: Game start went back to 0 % when it should be at about 50". The bar was
 * this run's weight against this run's plan (only what is LEFT). Now: a group's whole weight is kept in shader_totals.txt
 * (the largest plan seen: a fresh start's), and done = that total - what this run's plan found left + this run's work. */
static LONG64 g_bld_T[SB_NGROUP], g_bld_base[SB_NGROUP], g_bld_wleft0[SB_NGROUP] = {-1, -1, -1, -1, -1};
static void bld_totals_load(void) {
    char ln[96];
    FILE *fp = fopen(vkc_file("shader_totals.txt"), "rb");
    while (fp && fgets(ln, sizeof ln, fp)) { int g; long long t; if (sscanf(ln, "%d %lld", &g, &t) == 2 && g >= 0 && g < SB_NGROUP) g_bld_T[g] = t; }
    if (fp) fclose(fp);
    fp = fopen(vkc_file("shader_groups.txt"), "rb");      /* the weight left at the last save, for the groups this run does not plan */
    while (fp && fgets(ln, sizeof ln, fp)) { int g, d, t; long long w; if (sscanf(ln, "%d %d %d %lld", &g, &d, &t, &w) == 4 && g >= 0 && g < SB_NGROUP) g_bld_wleft0[g] = w; }
    if (fp) fclose(fp);
}
static void bld_totals_plan(int mask) {            /* after the plan */
    for (int g = 0; g < SB_NGROUP; g++) {
        if (mask >> g & 1) { if (g_bld_T[g] < g_bld_wtot[g]) g_bld_T[g] = g_bld_wtot[g]; g_bld_base[g] = g_bld_T[g] - g_bld_wtot[g]; }
        else g_bld_base[g] = g_bld_T[g] > 0 && g_bld_wleft0[g] >= 0 && g_bld_wleft0[g] <= g_bld_T[g] ? g_bld_T[g] - g_bld_wleft0[g] : 0;
    }
    FILE *fp = fopen(vkc_file("shader_totals.txt"), "wb");
    if (fp) { for (int g = 0; g < SB_NGROUP; g++) fprintf(fp, "%d %lld\n", g, (long long)g_bld_T[g]); fclose(fp); }
}
static void bld_status(int state, const char *line) {
    SbShared *b = g_sb;
    LONG64 done = 0, tot = 0;                      /* this run only (the rate and the time left) */
    b->state = state;
    if (line) snprintf(b->line, sizeof b->line, "%s", line);
    for (int g = 0; g < SB_NGROUP; g++) {
        LONG64 T = g_bld_T[g] > 0 ? g_bld_T[g] : g_bld_wtot[g], d = g_bld_base[g] + g_bld_wdone[g];
        b->wt_total[g] = T; b->wt_done[g] = d > T ? T : d;
        done += g_bld_wdone[g]; tot += g_bld_wtot[g];
    }
    {   int fd[SB_NGROUP] = {0}, ft[SB_NGROUP] = {0};
        for (int f = 0; f < g_prep_nfiles; f++) { int g = g_bld_grp[f]; if (g) { ft[g]++; if (g_prep_file[f].done) fd[g]++; } }
        fd[0] = ft[0] = g_bld_u0;
        for (int f = 0; f < g_prep_nfiles; f++) if (g_bld_hasu[f]) { ft[0]++; if (g_bld_listed[f] & 1) fd[0]++; }
        for (int g = 0; g < SB_NGROUP; g++) { b->files_done[g] = fd[g]; b->files_total[g] = ft[g]; }
    }
    {   /* time left: the measured rate of this run (weight per second) once 20 s of work are in; the giants being made count with their share */
        double el = g_bld_t_work ? bld_secs(g_bld_t_work) : 0, eff = (double)done;
        LARGE_INTEGER f; QueryPerformanceFrequency(&f);
        double k = big_secs_per_wt();
        int nb = 0;
        for (int i = 0; i < 8; i++) if (g_bigslot[i].on == 1) {
            double e = (double)(tk() - g_bigslot[i].t0) / (double)f.QuadPart, ex = (double)g_bigslot[i].w * k, r = ex > 0 ? e / ex : 0;
            /* user 2026-12-08: "stuck at 99 % for 20 s or longer". Compile time is NOT a function of size (log: 21.5 KB 4.5 s,
             * 28 KB 95-110 s), so the estimate is often short. Linear to 80 % at the estimate's 80 %, then it eases (86 % at
             * the estimate, 97 % at twice it) instead of sitting at a cap; the panel shows the seconds too. */
            if (r > 0.8) r = 0.8 + 0.2 * (1.0 - exp(-(r - 0.8) / 0.6));
            if (r > 0.995) r = 0.995;
            eff += (double)g_bigslot[i].w * r;
            if (nb < 3) { b->big_kb[nb] = (g_bigslot[i].len + 512) >> 10; b->big_pct[nb] = (int)(r * 100); b->big_s[nb] = (int)e; nb++; }
        }
        b->nbig = nb;
        b->eta_s = el > 20 && eff > 0 && tot > done ? (int)((double)(tot - eff) * el / eff) : tot && done >= tot ? 0 : -1;
    }
    b->stages = g_prep_stages;
}
static void bld_groups_write(void) {               /* the menu's numbers while no builder runs */
    FILE *fp = fopen(vkc_file("shader_groups.txt"), "wb");
    if (!fp) return;
    for (int g = 0; g < SB_NGROUP; g++) fprintf(fp, "%d %d %d %lld\n", g, (int)g_sb->files_done[g], (int)g_sb->files_total[g], (long long)(g_sb->wt_total[g] - g_sb->wt_done[g]));      /* + the weight left (shader_totals.txt holds the whole) */
    fclose(fp);
}
/* the pipeline cache, then the lists: only what was finished BEFORE the cache was read out */
static void bld_save(const char *why) {
    static uint8_t snap[PREP_MAX_FILES];
    for (int f = 0; f < g_prep_nfiles; f++) snap[f] = g_bld_fin[f] & ~g_bld_listed[f];
    static uint8_t whole[PREP_MAX_FILES];          /* the rest is made, and the drawn pass too if it was due */
    int start_all = 1, nstart = 0;
    for (int f = 0; f < g_prep_nfiles; f++) whole[f] = (snap[f] & 2) && (!(g_bld_need[f] & 1) || (g_bld_fin[f] & 1));
    for (int f = 0; f < g_prep_nfiles; f++) if (g_bld_grp[f] == 1) { nstart++; if (!whole[f] && !g_prep_file[f].done) start_all = 0; }
    LONG64 t0 = tk();
    int marker = nstart && start_all && GetFileAttributesA(g_prep_marker) == INVALID_FILE_ATTRIBUTES;
    char ln[160];
    snprintf(ln, sizeof ln, "Saving the shader cache (%s)...", why);
    bld_status(SB_SAVING, ln);
    InterlockedExchange(&g_pc_last_ok, -1);
    pcache_save_at(3, marker);
    if (g_pc_last_ok != 1) { printf("nvn_vk_bld: the pipeline cache was NOT written (%s): nothing is listed as finished\n", why); fflush(stdout); return; }
    g_sb->saves++; g_sb->last_save_s = (int)bld_secs(t0);
    EnterCriticalSection(&g_sh_lock);
    FILE *ad = fopen(vkc_file("area_done.txt"), "ab"), *bd = fopen(vkc_file("builder_done.txt"), "ab");
    int nw = 0, nu = 0;
    for (int f = 0; f < g_prep_nfiles; f++) {
        if (!snap[f]) continue;
        if ((snap[f] & 1) && !g_bld_udone[f]) { if (bd) fprintf(bd, "%c %s\n", g_bld_hasu[f] ? 'u' : 'z', g_prep_file[f].name); g_bld_udone[f] = 1; nu += g_bld_hasu[f]; }      /* z: none of its variations was drawn */
        if (whole[f] && !g_prep_file[f].done) { if (ad) fprintf(ad, "%s\n", g_prep_file[f].name); g_prep_file[f].done = 1; nw++; }
        g_bld_listed[f] |= snap[f];
    }
    if (ad) fclose(ad);
    if (bd) { fprintf(bd, "n %d\n", g_nused); fclose(bd); }      /* the lines above hold for this "drawn before" list */
    LeaveCriticalSection(&g_sh_lock);
    bld_status(SB_WORKING, NULL);
    bld_groups_write();
    printf("nvn_vk_bld: cache saved (%s) in %.1f s: %d containers finished whole, %d with their drawn variations%s\n", why, bld_secs(t0), nw, nu, marker ? "; the game-start group is complete: marker written (no first-start screen)" : "");
    fflush(stdout);
}
static void bld_check_fin(void) {                  /* passes whose jobs are all done */
    for (int f = 0; f < g_prep_nfiles; f++)
        for (int p = 1; p <= 2; p <<= 1)
            if ((g_bld_walked[f] & p) && !(g_bld_fin[f] & p) && g_bld_left[f] <= 0) g_bld_fin[f] |= (uint8_t)p;
}
/* waits while the workers are paused (cmd), saves on the way into a pause; returns 1 when a stop was asked */
static int g_bld_restart;                          /* the memory limit was reached: exit code 4 */
static int bld_poll(LONG64 *last_save) {
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    bld_check_fin();
    if (g_sb->cmd == SB_STOP || g_m4_quit) return 1;
    {   static double lim = -1;                    /* TEST (a run by hand, no menu): SPLAT_BLD_TIME=<s> = a stop after that long */
        if (lim < 0) lim = getenv("SPLAT_BLD_TIME") ? atof(getenv("SPLAT_BLD_TIME")) : 0;
        if (lim > 0 && g_bld_t_work && bld_secs(g_bld_t_work) > lim) { printf("nvn_vk_bld: SPLAT_BLD_TIME=%.0f reached: stop\n", lim); return 1; }
    }
    {   /* 2026-12-08, OVERNIGHT runs (user: "leave the computer on overnight for all of them to compile"): the process grew
         * 1.8 -> 7 GB over a few runs (driver + 0.9 GB cache + giants in flight). Over SPLAT_BLD_MEM_MB (default 60 % of
         * the RAM) it saves and ends with code 4; the picker starts it again at once (it resumes from the lists). */
        static LONG64 last; static unsigned long long cap;
        if (!cap) { MEMORYSTATUSEX ms = {sizeof ms}; GlobalMemoryStatusEx(&ms); const char *e = getenv("SPLAT_BLD_MEM_MB"); cap = e && atoll(e) > 0 ? (unsigned long long)atoll(e) << 20 : ms.ullTotalPhys / 10 * 6; }
        if (tk() - last > fq.QuadPart) {
            PROCESS_MEMORY_COUNTERS_EX pm; memset(&pm, 0, sizeof pm); pm.cb = sizeof pm;
            last = tk();
            K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pm, sizeof pm);
            g_sb->mem_mb = (int32_t)(pm.PrivateUsage >> 20);
            /* 2026-12-08 (user: "chugging at a few large shaders"): Octo Expansion's giants take ~3-4 GB each WHILE compiling
             * (freed after): 6 at once passed the limit in 5 min, the restart threw them away, the same giants started
             * again: 29 jobs in 310 s, a loop. Now: over 50 % of the limit no new giant starts (the running ones finish,
             * the small jobs go on); under 35 % they start again. The restart is only for memory that does not come back:
             * over the limit with no giant running, or over 4/3 of it (80 % of the RAM) whatever runs. */
            {   unsigned long long u = pm.PrivateUsage; LONG h = g_big_hold;
                if (!h && u > cap / 2) { InterlockedExchange(&g_big_hold, 1); printf("nvn_vk_bld: memory %llu MB: no new large shader until it is under %llu MB (%d running finish)\n", u >> 20, (cap / 100 * 35) >> 20, g_gq_running); }
                else if (h && u < cap / 100 * 35) { InterlockedExchange(&g_big_hold, 0); printf("nvn_vk_bld: memory %llu MB: large shaders start again\n", u >> 20); }
            }
            if (pm.PrivateUsage > cap / 3 * 4 || (pm.PrivateUsage > cap && !g_gq_running)) { printf("nvn_vk_bld: memory %llu MB over the limit %llu MB: save, end with code 4 (the menu starts the builder again)\n", (unsigned long long)(pm.PrivateUsage >> 20), cap >> 20); fflush(stdout); g_bld_restart = 1;
                if (g_gq_running > 0) {            /* E-BLD2: the next run must not start the same giants the same way */
                    int p = big_par();
                    if (p > 1) { FILE *f = fopen(vkc_file("bld_bigpar.txt"), "wb"); if (f) { fprintf(f, "%d\n", p / 2); fclose(f); } printf("nvn_vk_bld: %d large shaders were running: the next run makes at most %d at once (bld_bigpar.txt)\n", g_gq_running, p / 2); }
                    else { FILE *f = fopen(vkc_file("bld_bigskip.txt"), "ab");
                        for (int i = 0; i < 8; i++) if (g_bigslot[i].on == 1) { if (f) fprintf(f, "%016llx\n", (unsigned long long)g_bigslot[i].hb); printf("nvn_vk_bld: large shader %016llx (%ld bytes) passed the limit alone: left to its first draw from now on\n", (unsigned long long)g_bigslot[i].hb, (long)g_bigslot[i].len); }
                        if (f) fclose(f); }
                    fflush(stdout);
                }
                return 1; }
        }
    }
    if (g_sb->cmd == SB_PAUSE) {
        InterlockedExchange(&g_bld_pause, 1);
        bld_status(SB_PAUSED, "Paused (a shader being compiled finishes first)");
        int saved = 0;
        while (g_sb->cmd == SB_PAUSE && !g_m4_quit) {
            Sleep(250);
            bld_check_fin();
            if (!saved && g_gq_running == 0) { bld_save("pause"); saved = 1; *last_save = tk(); }      /* a kill while paused loses nothing */
            bld_status(SB_PAUSED, saved ? "Paused" : NULL);
        }
        InterlockedExchange(&g_bld_pause, 0);
        if (g_sb->cmd == SB_STOP || g_m4_quit) return 1;
        bld_status(SB_WORKING, "Resumed");
    }
    int any = 0;
    for (int f = 0; f < g_prep_nfiles && !any; f++) if (g_bld_fin[f] & ~g_bld_listed[f]) any = 1;
    if (tk() - *last_save > 300 * fq.QuadPart && (any || g_pc_dirty - g_pc_dirty_saved >= 32)) { bld_save("every 5 minutes"); *last_save = tk(); }
    return 0;
}
static int g_chk_part;
static void bld_check_progress(long done, long total, long missing, long filled, double secs) {      /* the check pass, every second */
    char ln[160];
    snprintf(ln, sizeof ln, "Checking every shader is in the cache%s: %ld of %ld checked, %ld missing, %ld compiled", g_chk_part ? " (large ones)" : "", done, total, missing, filled);
    if (done > 50 && done < total) g_sb->eta_s = (int32_t)(secs / (double)done * (double)(total - done));
    bld_status(SB_WORKING, ln);
    static double last; if (secs - last >= 30 || secs < last) { last = secs; printf("nvn_vk_bld: %s (%.0f s)\n", ln, secs); fflush(stdout); }
    static double lsave; if (secs < lsave) lsave = 0;
    if (secs - lsave >= 300 && filled) { lsave = secs; bld_save("check pass, every 5 minutes"); }      /* a crash loses at most 5 minutes (the workers go on; the cache is thread-safe) */
}
/* 2026-12-27 (E091): the stages of the engine's .sharcb archives (post-process, lighting, ocean): no BNSH container holds
 * them, so the passes below never made them and a new PC compiled ~100 in play (the first Plaza load). tools/51 cuts the
 * ones the release's list names out of the player's files into <store>/raw_stages.bin ("SPRAWST2", count, then per stage:
 * u32 stage, u32 code length, u32 constant data length, the code, the constant data); they are made here first, on 8 threads, as the game hands them over (key 0, fo 0). */
static uint8_t **g_raw_code; static uint32_t *g_raw_len, *g_raw_stage, *g_raw_cl; static volatile LONG g_raw_next, g_raw_ok; static LONG g_raw_n;
static DWORD WINAPI bld_raw_worker(void *arg) {
    (void)arg;
    for (LONG i; (i = InterlockedIncrement(&g_raw_next) - 1) < g_raw_n;) {
        SSrc s; memset(&s, 0, sizeof s);
        s.stage = (int)g_raw_stage[i]; s.code_len = (int)g_raw_len[i]; s.code = g_raw_code[i];
        if (g_raw_cl[i]) { s.cdata = g_raw_code[i] + ((g_raw_len[i] + 15) & ~15u) + 128; s.cdata_size = g_raw_cl[i]; }
        PrepSt r = prep_stage(&s, 0, 0, NULL);
        if (r.ok) InterlockedIncrement(&g_raw_ok);
    }
    return 0;
}
static void bld_raw(void) {
    char path[400]; snprintf(path, sizeof path, "%s/raw_stages.bin", g_prep_dir);
    FILE *fp = fopen(path, "rb");
    char m[8]; uint32_t n = 0;
    if (!fp) { printf("nvn_vk_bld: no raw_stages.bin in the store (prepared before 2026-12-27: tools/51 --raw-only makes it)\n"); return; }
    if (fread(m, 1, 8, fp) != 8 || memcmp(m, "SPRAWST2", 8) || fread(&n, 4, 1, fp) != 1 || n > 100000) { fclose(fp); return; }
    g_raw_code = calloc(n, sizeof *g_raw_code); g_raw_len = calloc(n, 4); g_raw_stage = calloc(n, 4); g_raw_cl = calloc(n, 4);
    LONG k = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t h[3];
        if (fread(h, 4, 3, fp) != 3 || h[0] > 1 || !h[1] || h[1] > (16u << 20) || h[2] > 4096) break;
        size_t co = ((h[1] + 15) & ~15u) + 128;   /* the code, slack past its end (as the container buffers have), the constant data */
        uint8_t *c = calloc(1, co + h[2] + 16);
        if (!c || fread(c, 1, h[1], fp) != h[1] || (h[2] && fread(c + co, 1, h[2], fp) != h[2])) { free(c); break; }
        g_raw_code[k] = c; g_raw_len[k] = h[1]; g_raw_stage[k] = h[0]; g_raw_cl[k] = h[2]; k++;
    }
    fclose(fp);
    g_raw_n = k;
    LONG64 t0 = tk();
    bld_status(SB_WORKING, "Compiling the post-process shaders");
    HANDLE th[8]; int nt = 0;
    for (int t = 0; t < 8; t++) if ((th[nt] = CreateThread(NULL, 1 << 20, bld_raw_worker, NULL, 0, NULL)) != NULL) nt++;
    if (nt) WaitForMultipleObjects((DWORD)nt, th, TRUE, INFINITE); else bld_raw_worker(NULL);
    for (int t = 0; t < nt; t++) CloseHandle(th[t]);
    printf("nvn_vk_bld: .sharcb stages (raw_stages.bin): %ld of %ld made in %.1f s\n", (long)g_raw_ok, (long)g_raw_n, bld_secs(t0));
    fflush(stdout);
    for (LONG i = 0; i < g_raw_n; i++) free(g_raw_code[i]);
    free(g_raw_code); free(g_raw_len); free(g_raw_stage); free(g_raw_cl);
}
static void bld_main(const char *dir) {
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    const char *nm = getenv("SPLAT_BLD_SHM");
    HANDLE mh = nm && nm[0] ? OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, nm) : NULL;
    g_sb = mh ? (SbShared *)MapViewOfFile(mh, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SbShared)) : NULL;
    if (!g_sb) g_sb = &g_sb_local;                 /* started by hand: the log only */
    g_sb->magic = SB_MAGIC; g_sb->groups = bld_on();
    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);      /* overnight: the PC does not go to sleep while this runs (the screen may) */
    int mask = bld_on();
    (void)dir;
    printf("nvn_vk_bld: SHADER BUILDER: groups %s%s%s%s%s, %d containers in the store, %s\n", mask & 1 ? "drawn-before " : "", mask & 2 ? "game-start " : "", mask & 4 ? "hero " : "", mask & 8 ? "octo " : "", mask & 16 ? "multiplayer+other " : "", g_prep_nfiles, g_sb == &g_sb_local ? "no menu (log only)" : "the menu shows the progress");
    bld_status(SB_READING, "Reading the list of shaders drawn before");
    for (int f = 0; f < g_prep_nfiles; f++) g_bld_grp[f] = g_prep_file[f].common ? 1 : (g_prep_file[f].pack & 2) ? 2 : (g_prep_file[f].pack & 4) ? 3 : 4;      /* 4: in no pack = multiplayer & other modes (user 2026-12-08: local play, CPU play later) */
    bld_totals_load();
    bld_used_load();                               /* also when that group is not chosen: the rest pass leaves out the drawn variations of a container whose drawn pass is done */
    {   /* builder_done.txt: the drawn passes of earlier runs, under the same marker as area_done.txt. Its "n <count>" lines
         * name the size of the drawn list they were made with: when the user has drawn more since, the lines are dropped
         * and every unfinished container is looked at again (what was made is then a record read + a cache hit). */
        char ln[400], mk[300];
        int ok = 0, lastn = -1;
        static uint8_t ud[PREP_MAX_FILES], uu[PREP_MAX_FILES];
        snprintf(mk, sizeof mk, "marker %s", g_prep_marker);
        FILE *bf = fopen(vkc_file("builder_done.txt"), "rb");
        if (bf && fgets(ln, sizeof ln, bf)) { ln[strcspn(ln, "\r\n")] = 0; ok = !strcmp(ln, mk); }
        while (ok && bf && fgets(ln, sizeof ln, bf)) {
            ln[strcspn(ln, "\r\n")] = 0;
            if (ln[0] == 'n' && ln[1] == ' ') { lastn = atoi(ln + 2); continue; }
            if ((ln[0] != 'u' && ln[0] != 'z') || ln[1] != ' ') continue;
            for (int i = 0; i < g_prep_nfiles; i++) if (!strcmp(ln + 2, g_prep_file[i].name)) { ud[i] = 1; uu[i] = ln[0] == 'u'; break; }
        }
        if (bf) fclose(bf);
        if (ok && lastn >= 0 && lastn != g_nused) { printf("nvn_vk_bld: the \"drawn before\" list grew (%d -> %d stage codes): every unfinished container is looked at again\n", lastn, g_nused); ok = 0; }
        if (ok) for (int i = 0; i < g_prep_nfiles; i++) if (ud[i]) { g_bld_udone[i] = 1; g_bld_u0 += uu[i]; }
        if (!ok) { bf = fopen(vkc_file("builder_done.txt"), "wb"); if (bf) { fprintf(bf, "%s\n", mk); fclose(bf); } }
    }
    /* the passes: 1 = drawn variations (any container not finished whole), 2 = the rest of a chosen group's container */
    for (int f = 0; f < g_prep_nfiles; f++) {
        if (g_prep_file[f].done) continue;
        if ((mask & 1) && !g_bld_udone[f] && g_nused) g_bld_need[f] |= 1;
        if (g_bld_grp[f] && (mask >> g_bld_grp[f] & 1)) g_bld_need[f] |= 2;
    }
    /* the plan (reading only): each pass's weight, in the queue order below, so the totals match what is queued */
    static const int order[4] = {1, 2, 3, 4};
    LONG64 tp = tk();
    bld_status(SB_PLANNING, "Counting the shaders to make");
    for (int p = 1; p <= 2 && !g_m4_quit; p <<= 1)
        for (int oi = 0; oi < 4; oi++)
            for (int f = 0; f < g_prep_nfiles && !g_m4_quit; f++) {
                if (g_bld_grp[f] != order[oi] || !(g_bld_need[f] & p)) continue;
                if (g_sb->cmd == SB_STOP) { bld_status(SB_DONE, "Stopped before compiling"); printf("nvn_vk_bld: stopped while counting (nothing made, nothing to save)\n"); fflush(stdout); ExitProcess(0); }
                uint8_t *raw;
                int nj = 0;
                if (!bld_read(f, &raw)) { g_bld_need[f] &= (uint8_t)~p; continue; }
                LONG64 w0 = g_wt_plan;
                g_walk_filter = p == 1 ? 1 : (g_bld_need[f] & 1) || g_bld_udone[f] ? 2 : 0;
                cont_walk((uint64_t)(uintptr_t)(raw + 16), (uint64_t)g_prep_file[f].size, -6, &nj, 0);
                g_walk_filter = 0;
                free(raw);
                g_bld_wtot[p == 1 ? 0 : g_bld_grp[f]] += g_wt_plan - w0;
                if (!nj) { g_bld_walked[f] |= (uint8_t)p; g_bld_fin[f] |= (uint8_t)p; }      /* nothing of this kind in it: finished as it is */
                else if (p == 1) g_bld_hasu[f] = 1;
                if ((f & 63) == 0) { char ln[160]; snprintf(ln, sizeof ln, "Counting the shaders to make (%s)", g_prep_file[f].name); bld_status(SB_PLANNING, ln); }
            }
    bld_totals_plan(mask);
    bld_status(SB_PLANNING, "Plan ready");
    printf("nvn_vk_bld: plan in %.1f s: weight drawn-before %lld, game start %lld, Hero Mode %lld, Octo Expansion %lld, multiplayer & other %lld; %d containers with drawn variations to make\n", bld_secs(tp),
           (long long)g_bld_wtot[0], (long long)g_bld_wtot[1], (long long)g_bld_wtot[2], (long long)g_bld_wtot[3], (long long)g_bld_wtot[4], g_sb->files_total[0] - g_bld_u0);
    fflush(stdout);
    /* the queue: drawn first (every group), then the rest, group by group; at most ~1500 small jobs waiting (each holds a copy of its code) */
    LONG64 last_save = tk(), last_log = tk();
    int stop = 0;
    g_bld_t_work = tk();
    g_prep_urgent = 1; WakeAllConditionVariable(&g_jq_cv);      /* no game: every worker at normal priority (the process itself runs below normal) */
    if (mask & 2) bld_raw();                       /* with the game-start group: drawn in the Plaza and the menus */
    bld_status(SB_WORKING, "Compiling");
    for (int p = 1; p <= 2 && !stop; p <<= 1)
        for (int oi = 0; oi < 4 && !stop; oi++)
            for (int f = 0; f < g_prep_nfiles && !stop; f++) {
                if (g_bld_grp[f] != order[oi] || !(g_bld_need[f] & p) || (g_bld_walked[f] & p)) continue;
                while (g_bld_q[0] - g_bld_d[0] > 1500 && !(stop = bld_poll(&last_save))) { Sleep(100); bld_status(SB_WORKING, NULL); }
                if (stop || (stop = bld_poll(&last_save))) break;
                uint8_t *raw;
                int nj = 0;
                if (!bld_read(f, &raw)) continue;
                pdbg_file(raw + 16, g_prep_file[f].size, f, p == 1 ? "builder drawn" : "builder rest");
                g_walk_filter = p == 1 ? 1 : (g_bld_need[f] & 1) || g_bld_udone[f] ? 2 : 0;
                g_walk_bfile = 1 + f + ((p == 1 ? 0 : g_bld_grp[f]) << 16);
                InterlockedIncrement(&g_bld_left[f]);      /* held while walking: the file is not finished before all its jobs are queued */
                t_walk_f = f;
                cont_walk((uint64_t)(uintptr_t)(raw + 16), (uint64_t)g_prep_file[f].size, -5, &nj, 0);
                t_walk_f = -1;
                g_walk_filter = 0; g_walk_bfile = 0;
                free(raw);
                g_bld_walked[f] |= (uint8_t)p;
                InterlockedDecrement(&g_bld_left[f]);
                {   char ln[160];
                    snprintf(ln, sizeof ln, "%s: %s", p == 1 ? "Drawn before" : order[oi] == 1 ? "Game start" : order[oi] == 2 ? "Hero Mode" : order[oi] == 3 ? "Octo Expansion" : "Multiplayer & other", g_pdbg_file);
                    bld_status(SB_WORKING, ln);
                }
            }
    while (!stop && (g_bld_q[0] > g_bld_d[0] || g_bld_q[1] > g_bld_d[1])) {      /* the last jobs */
        Sleep(250);
        if ((stop = bld_poll(&last_save)) != 0) break;
        bld_status(SB_WORKING, g_bld_q[0] > g_bld_d[0] ? NULL : "Large shaders left");
        if (tk() - last_log > 30 * fq.QuadPart) { last_log = tk(); printf("nvn_vk_bld: %ld of %ld jobs done (large: %ld of %ld)\n", (long)(g_bld_d[0] + g_bld_d[1]), (long)(g_bld_q[0] + g_bld_q[1]), (long)g_bld_d[1], (long)g_bld_q[1]); fflush(stdout); }
    }
    InterlockedExchange(&g_bld_pause, 1);          /* no new job from here */
    if (stop) { bld_status(SB_SAVING, "Stopping"); Sleep(1500); }      /* the small jobs being made end (a large one goes on in the driver: dropped) */
    bld_check_fin();
    bld_save(stop ? "stop" : "all done");
    if (!stop && !g_bld_restart && !(getenv("SPLAT_BLD_CHECK") && !atoi(getenv("SPLAT_BLD_CHECK")))) {
        /* 2026-12-22 (E085): the CHECK PASS. Every stage record whose library is not in the pipeline cache is compiled now.
         * A record is written before its library is compiled, and a container counts as finished once listed; a run that
         * ends before the next cache save (a crash, a kill, a memory restart, a game window closed while saving: E084)
         * left records without their library, and nothing made them again: 41k of 55k on the developer's PC. Asked of the
         * driver without compiling (FAIL_ON_PIPELINE_COMPILE_REQUIRED, ~35 s for 18k records); small ones 8 at a time,
         * large ones 2 at a time (memory). Stop in the launcher ends it; the cache is saved after each part. */
        static const struct { long lo, hi; int threads; const char *what; } part[2] = {{0, 128L << 10, 8, "Checking every shader is in the cache"}, {128L << 10, 1L << 30, 2, "Checking every shader is in the cache (large ones)"}};
        LONG64 tc = tk();
        long filled = 0, left = 0;
        for (int k = 0; k < 2 && g_sb->cmd != SB_STOP; k++) {
            bld_status(SB_WORKING, part[k].what);
            memset(&g_au, 0, sizeof g_au);
            g_au.set = 1; g_au.threads = part[k].threads; g_au.fill = 1L << 30; g_au.fill_min = part[k].lo; g_au.fill_max = part[k].hi; g_au.stop = &g_sb->cmd; g_au.out = vkc_file("stage_check.txt"); g_au.progress = bld_check_progress; g_chk_part = k;
            stage_audit();
            filled += g_au.filled; if (k == 0) left = g_au.miss;
            printf("nvn_vk_bld: check pass, part %d: %ld missing stage libraries compiled\n", k + 1, (long)g_au.filled); fflush(stdout);
            if (g_au.filled) bld_save(k ? "check pass, large" : "check pass");
        }
        printf("nvn_vk_bld: CHECK PASS in %.0f s: %ld stage libraries were missing from the cache, %ld compiled now%s\n", bld_secs(tc), left, filled, g_sb->cmd == SB_STOP ? " (stopped: the rest next time)" : "");
        fflush(stdout);
        if (g_sb->cmd == SB_STOP) stop = 1;
    }
    if (!stop) remove(vkc_file("bld_bigpar.txt"));  /* E-BLD2: a finished build goes back to the full giant count */
    bld_status(SB_DONE, g_bld_restart ? "Restarting (memory)" : stop ? "Stopped; it goes on from here next time" : "All chosen shaders are ready");
    printf("nvn_vk_bld: %s after %.0f s: %ld jobs done of %ld queued, %lld stage variants made (%lld vertex layout versions asked for, E056)\n", stop ? "STOPPED" : "FINISHED", bld_secs(g_bld_t_work), (long)(g_bld_d[0] + g_bld_d[1]), (long)(g_bld_q[0] + g_bld_q[1]), (long long)g_prep_stages, (long long)g_vl_made);
    fflush(stdout);
    ExitProcess(g_bld_restart ? 4 : 0);
}
static int prepfile_cmp(const void *a, const void *b) { const PrepFile *x = a, *y = b; return x->size < y->size ? 1 : x->size > y->size ? -1 : strcmp(x->name, y->name); }
static void prep_line(const char *what) {
    PROCESS_MEMORY_COUNTERS_EX pm;
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    long long made = 0, libs = 0;
    memset(&pm, 0, sizeof pm); pm.cb = sizeof pm;
    K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pm, sizeof pm);
    EnterCriticalSection(&g_sh_lock);
    for (int i = 0; i < 4096; i++) for (VStage *v = g_vstage[i]; v; v = v->next) { if (v->ok) made++; if (v->lib) libs++; if (v->lib2) libs++; }
    long long q = (long long)g_pq_queued, d = (long long)g_pq_done;
    LeaveCriticalSection(&g_sh_lock);
    printf("nvn_vk_prep: %s: %d of %d containers read, %lld variations, %lld of %lld done by the workers, %.1f s after its start (frame %lld, %s); stage variants in memory %lld, stage libraries %lld; process memory: %llu MB private, %llu MB working set\n",
           what, g_prep_read, g_prep_nfiles, (long long)g_prep_vars, d, q, (double)((g_prep_t1 ? g_prep_t1 : tk()) - g_prep_t0) / (double)fq.QuadPart, (long long)nvn_front_frame_next(), g_in_fight ? "IN A FIGHT" : "no fight",
           made, libs, (unsigned long long)(pm.PrivateUsage >> 20), (unsigned long long)(pm.WorkingSetSize >> 20));
    fflush(stdout); { void display_title_note(const char *); char tn[200]; if (nvn_front_frame_next() <= 2 && g_prep_nfiles && g_prep_read < g_prep_nfiles) { snprintf(tn, sizeof tn, "first start: preparing the shaders, %d of %d (once; can take 10-30 min on a laptop GPU, the window stays black)", g_prep_read, g_prep_nfiles); display_title_note(tn); } else display_title_note(NULL); }      /* (issue #57 / testers: a black window for minutes) */
}
static int prep_list(const char *dir) {
    char pat[300];
    WIN32_FIND_DATAA fd;
    g_prep_nfiles = 0;
    snprintf(pat, sizeof pat, "%s/*.bnsh", dir);
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do { if (g_prep_nfiles < PREP_MAX_FILES && strlen(fd.cFileName) < 40) { strcpy(g_prep_file[g_prep_nfiles].name, fd.cFileName); g_prep_file[g_prep_nfiles++].size = fd.nFileSizeLow; } } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    return g_prep_nfiles;
}
static DWORD WINAPI prep_main(void *arg) {
    /* session 11: the default store is the one the HOST writes (nvn_vk_store.c: 393 containers of effect / container files
     * + the layout archives' ones); the folder of the Python tool (..\cache\vk_containers) is used only when named. */
    const char *dir = getenv("SSBU_VK_CONTAINERS") ? getenv("SSBU_VK_CONTAINERS") : "cache/vk_containers2";
    char path[400];
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    (void)arg;
    /* Session 12: the store belongs to ONE data.arc. `store_source.txt` in the store's folder holds the archive's size and
     * modification time; an archive that differs (a game update, another dump) makes the store stale: its *.bnsh files and
     * the preparation's marker are removed and the store is built again. A store without the file (made before session 12)
     * is taken as belonging to the archive that is there now and gets the file. */
    char stamp[96] = "", spath[400];
    int stale = 0;
    {   const char *rom = getenv("SSBU_ROMFS");
        char arc[400];
        WIN32_FILE_ATTRIBUTE_DATA fa;
        snprintf(arc, sizeof arc, "%s\\data.arc", rom && rom[0] ? rom : "..\\romfs");
        if (GetFileAttributesExA(arc, GetFileExInfoStandard, &fa)) snprintf(stamp, sizeof stamp, "data.arc size %llu time %08lx%08lx\n", (unsigned long long)(((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow), (unsigned long)fa.ftLastWriteTime.dwHighDateTime, (unsigned long)fa.ftLastWriteTime.dwLowDateTime);
        snprintf(spath, sizeof spath, "%s/store_source.txt", dir);
        FILE *sf = fopen(spath, "rb");
        char was[96] = "";
        if (sf) { if (!fgets(was, sizeof was, sf)) was[0] = 0; fclose(sf); }
        if (stamp[0] && was[0] && strcmp(stamp, was)) {
            stale = 1;
            printf("nvn_vk_store: STALE: the container store in %s was made from another data.arc (%.60s now: %.60s): its files and the preparation's marker are removed, the store is built again\n", dir, was, stamp);
            if (prep_list(dir)) for (int i = 0; i < g_prep_nfiles; i++) { snprintf(path, sizeof path, "%s/%s", dir, g_prep_file[i].name); DeleteFileA(path); }
            DeleteFileA(g_prep_marker); g_prep_marked = 0;
            DeleteFileA(spath);
        }
    }
    snprintf(path, sizeof path, "%s/store_building.txt", dir);
    if (!prep_list(dir) || GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) {
        g_prep_state = 5;                          /* the store is being built: the progress overlay says so */
        vks_build(dir);
        prep_list(dir);
        stale = 1;
    }
    if (stamp[0] && g_prep_nfiles && (stale ||GetFileAttributesA(spath) == INVALID_FILE_ATTRIBUTES)) { FILE *sf = fopen(spath, "wb"); if (sf) { fputs(stamp, sf); fclose(sf); } }
    if (!g_prep_nfiles) {
        g_prep_state = 3;
        printf("nvn_vk_prep: NO PREPARATION: no *.bnsh file in %s and none could be made from data.arc. A container the game hands over inside a fight will be translated and compiled at its draws.\n", dir);
        if (bld_on()) { fflush(stdout); ExitProcess(3); }      /* the background builder: nothing to build (its menu says so) */
        return 0;
    }
    g_prep_state = 0;
    qsort(g_prep_file, (size_t)g_prep_nfiles, sizeof g_prep_file[0], prepfile_cmp);
    snprintf(g_prep_dir, sizeof g_prep_dir, "%s", dir);
    if (!area_on()) {   /* the index: every stage code of every file -> its file (hashing only); area mode goes by file opens instead (sources.txt) and needs no index */
        LONG64 ti = tk();
        if (getenv("SPLAT_HB_INDEX")) g_hbdump = fopen(getenv("SPLAT_HB_INDEX"), "wb");
        long long bytes = 0;
        for (int i = 0; i < g_prep_nfiles && !g_m4_quit; i++) {
            snprintf(path, sizeof path, "%s/%s", dir, g_prep_file[i].name);
            FILE *fp = fopen(path, "rb");
            if (!fp) continue;
            size_t n = g_prep_file[i].size;
            uint8_t *raw = n >= 0x60 ? malloc(n + 128) : NULL, *buf = raw ? raw + 16 : NULL;
            if (buf && fread(buf, 1, n, fp) == n && g32((uint64_t)(uintptr_t)buf) == 0x48534E42u) {
                int nj = 0;
                g_pix_cur = i; g_pix_lo = 0;
                if (pdbg_on() > 1) pdbg_file(buf, n, i, "index");      /* SPLAT_PREP_DEBUG=2: a line per file of the index too */
                cont_walk((uint64_t)(uintptr_t)buf, (uint64_t)n, -3, &nj, 0);
                g_prep_file[i].nvar = nj;
                if (g_pix_lo && g_pix_lo + 1024 <= (uint64_t)(uintptr_t)buf + n) g_pix_pool[i] = fnv(0xcbf29ce484222325ULL, (const void *)(uintptr_t)g_pix_lo, 1024);
                bytes += (long long)n;
                {   uint32_t no = g32((uint64_t)(uintptr_t)buf + 0x10);
                    char nm[48] = "";
                    if (no && no + 40 < n) snprintf(nm, sizeof nm, "%.40s", (const char *)buf + no);
                    g_prep_file[i].layout = strstr(nm, "ArchiveShader") != NULL;
                }
            }
            free(raw);
            fclose(fp);
        }
        for (int i = 0; i < g_prep_keep && i < PREP_MAX_FILES; i++) g_pix_announced[i] = 1;      /* made into memory by this thread anyway */
        g_pix_ready = 1;
        if (g_hbdump) { fclose(g_hbdump); g_hbdump = NULL; printf("splat_hbindex: written to %s\n", getenv("SPLAT_HB_INDEX")); }
        printf("nvn_vk_prep: index of the game's containers ready %.1f s after the start of the preparation (frame %lld): %d files, %lld MB, %lld (variation, file) entries, %lld of them a variation that another file holds too\n", (double)(tk() - ti) / (double)fq.QuadPart, (long long)nvn_front_frame_next(), g_prep_nfiles, bytes >> 20, (long long)g_pix_n, (long long)g_pix_shared);
        fflush(stdout);
    }
    if (area_on()) {   /* Splat2nRecomp area mode: the first-run list and the containers an earlier run prepared at their loading */
        char ln[400], mk[300];
        int nc = 0, nd = 0, ok = 0;
        snprintf(path, sizeof path, "%s/pack_start.txt", dir);      /* Splat2nRecomp 2026-12-07: the start pack (tools/52) if there, else common.txt */
        FILE *cf = fopen(path, "rb");
        const char *clist = cf ? "pack_start.txt" : "common.txt";
        if (!cf) { snprintf(path, sizeof path, "%s/common.txt", dir); cf = fopen(path, "rb"); }
        while (cf && fgets(ln, sizeof ln, cf)) { ln[strcspn(ln, "\r\n")] = 0; for (int i = 0; i < g_prep_nfiles; i++) if (!strcmp(ln, g_prep_file[i].name)) { g_prep_file[i].common = 1; nc++; break; } }
        if (cf) fclose(cf);
        if (!bld_on() && getenv("SPLAT_PREP_FIRST") && !atoi(getenv("SPLAT_PREP_FIRST"))) {      /* 2026-12-08 (the save picker's shader panel): no first-start screen; its containers are prepared at their loading like the others, and no marker is written */
            for (int i = 0; i < g_prep_nfiles; i++) g_prep_file[i].common = 0;
            if (nc) printf("nvn_vk_prep: SPLAT_PREP_FIRST=0: the %d containers of the first-start list are prepared at their loading instead (no first-start screen)\n", nc);
            nc = 0; g_prep_limited = 1;
        }
        snprintf(mk, sizeof mk, "marker %s", g_prep_marker);
        EnterCriticalSection(&g_sh_lock);
        FILE *df = fopen(vkc_file("area_done.txt"), "rb");
        char first[300] = "";
        if (df && fgets(ln, sizeof ln, df)) { ln[strcspn(ln, "\r\n")] = 0; ok = !strcmp(ln, mk); snprintf(first, sizeof first, "%s", ln); }
        if (!ok) {      /* 2026-12-10: a run with another marker (e.g. a test at another render scale) used to wipe the list for
                         * good; the list of each marker is now kept as area_done_<hash of its marker>.txt and comes back */
            char cur[300], keep[300];
            snprintf(cur, sizeof cur, "%s", vkc_file("area_done.txt"));
            if (df) { fclose(df); df = NULL; }
            if (!strncmp(first, "marker ", 7)) {
                snprintf(keep, sizeof keep, "%s/area_done_%016llx.txt", vkc_dir(), (unsigned long long)fnv(0xcbf29ce484222325ULL, first, strlen(first)));
                CopyFileA(cur, keep, FALSE);
            }
            snprintf(keep, sizeof keep, "%s/area_done_%016llx.txt", vkc_dir(), (unsigned long long)fnv(0xcbf29ce484222325ULL, mk, strlen(mk)));
            if (GetFileAttributesA(keep) != INVALID_FILE_ATTRIBUTES && CopyFileA(keep, cur, FALSE) && (df = fopen(cur, "rb")) && fgets(ln, sizeof ln, df)) {
                ln[strcspn(ln, "\r\n")] = 0; ok = !strcmp(ln, mk);
                if (ok) printf("nvn_vk_prep: the finished-container list of this marker came back from %s\n", keep);
            }
        }
        while (ok && df && fgets(ln, sizeof ln, df)) { ln[strcspn(ln, "\r\n")] = 0; for (int i = 0; i < g_prep_nfiles; i++) if (!strcmp(ln, g_prep_file[i].name)) { g_prep_file[i].done = 1; nd++; break; } }
        if (df) fclose(df);
        if (!ok) { df = fopen(vkc_file("area_done.txt"), "wb"); if (df) { fprintf(df, "%s\n", mk); fclose(df); } }      /* another GPU, driver or version: the list starts again */
        LeaveCriticalSection(&g_sh_lock);
        printf("nvn_vk_prep: AREA MODE: %d containers on the first-run list (%s), %d prepared at their loading by earlier runs; the others are prepared when the game loads them; stages over %d bytes left out\n", nc, nc ? clist : "NO pack_start.txt or common.txt: nothing at the first start", nd, prep_big());
        area_load_sources(dir);
        if (bld_on()) { bld_main(dir); return 0; }      /* 2026-12-08: the background shader builder (no game in this process) */
        if (!g_prep_marked) {                      /* the plan: the first-start list's total weight, for its screen (reading only) */
            LONG64 tp = tk();
            for (int i = 0; i < g_prep_nfiles && !g_m4_quit; i++) {
                if (!g_prep_file[i].common || g_prep_file[i].done) continue;      /* done: made by the background builder (save picker) */
                snprintf(path, sizeof path, "%s/%s", dir, g_prep_file[i].name);
                FILE *fp = fopen(path, "rb");
                if (!fp) continue;
                size_t n = g_prep_file[i].size;
                uint8_t *raw = n >= 0x60 ? malloc(n + 128) : NULL, *buf = raw ? raw + 16 : NULL;
                int nj = 0;
                if (buf && fread(buf, 1, n, fp) == n && g32((uint64_t)(uintptr_t)buf) == 0x48534E42u) { cont_walk((uint64_t)(uintptr_t)buf, (uint64_t)n, -6, &nj, 0); g_prep_file[i].nvar = nj; }
                free(raw); fclose(fp);
            }
            printf("nvn_vk_prep: plan of the first-start list: weight %lld (%.1f s)\n", (long long)g_wt_plan, (double)(tk() - tp) / (double)fq.QuadPart);
        }
    }
    int todo = g_prep_marked && g_prep_nfiles > g_prep_keep ? g_prep_keep : g_prep_nfiles;      /* marked: an earlier run prepared everything; only the containers kept in memory */
    if (getenv("SSBU_VK_PREP_LIMIT") && atoi(getenv("SSBU_VK_PREP_LIMIT")) > 0 && atoi(getenv("SSBU_VK_PREP_LIMIT")) < todo) { todo = atoi(getenv("SSBU_VK_PREP_LIMIT")); g_prep_limited = 1; printf("nvn_vk_prep: TEST: only the first %d containers are prepared (SSBU_VK_PREP_LIMIT): no marker will be written\n", todo); }
    SetThreadPriority(GetCurrentThread(), g_prep_loadall ? THREAD_PRIORITY_NORMAL : THREAD_PRIORITY_BELOW_NORMAL);
    if (g_prep_loadall) { g_prep_urgent = 1; WakeAllConditionVariable(&g_jq_cv); }    /* the start: no fight, every worker at normal priority */
    g_prep_t0 = tk();
    g_prep_state = 1;
    prep_line("start");
    LONG64 last = tk();
    /* session 11, the ORDER: (1) the files whose pool an earlier run saw laid INSIDE a fight (late_containers.txt), (2) the
     * layout archives' containers, smallest first (124 files, 9.6 MB: 12 of the 13 pools laid inside the first fight of run
     * s11n1 were of this kind: the fight's own screen layouts), (3) the others, largest first as before. Containers kept in
     * memory (SSBU_VK_PREP_KEEP, off) keep their old place: the first g_prep_keep of the size order. */
    static int ord[PREP_MAX_FILES];
    int no = 0, nlate = 0, nlay = 0;
    {   FILE *lf = fopen(vkc_file("late_containers.txt"), "rb");
        char ln[80];
        while (lf && fgets(ln, sizeof ln, lf)) { ln[strcspn(ln, "\r\n")] = 0; for (int i = 0; i < g_prep_nfiles; i++) if (!strcmp(ln, g_prep_file[i].name)) g_prep_file[i].late = 1; }
        if (lf) fclose(lf);
    }
    for (int i = 0; i < g_prep_keep && i < g_prep_nfiles; i++) ord[no++] = i;
    for (int i = g_prep_keep > 0 ? g_prep_keep : 0; i < g_prep_nfiles; i++) if (g_prep_file[i].late) { ord[no++] = i; nlate++; }
    for (int i = g_prep_nfiles - 1; i >= (g_prep_keep > 0 ? g_prep_keep : 0); i--) if (!g_prep_file[i].late && g_prep_file[i].layout) { ord[no++] = i; nlay++; }
    for (int i = g_prep_keep > 0 ? g_prep_keep : 0; i < g_prep_nfiles; i++) if (!g_prep_file[i].late && !g_prep_file[i].layout) ord[no++] = i;
    printf("nvn_vk_prep: order: %d file(s) whose pool an earlier run saw laid inside a fight, then %d layout-archive containers (smallest first), then %d others (largest first)\n", nlate, nlay, no - nlate - nlay);
    {   LONG64 t = 0; for (int oi = 0; oi < todo; oi++) if (!area_on() || (g_prep_file[ord[oi]].common && !g_prep_file[ord[oi]].done)) t += g_prep_file[ord[oi]].nvar; g_prep_total = t; }      /* the screen's real total (variations = jobs) */
    for (int oi = 0; oi < todo && !g_m4_quit; oi++) {
        int i = ord[oi];
        if (area_on() && (!g_prep_file[i].common || g_prep_file[i].done)) { g_prep_read = oi + 1; continue; }      /* area mode: at its loading (done: an earlier run or the background builder made it) */
        snprintf(path, sizeof path, "%s/%s", dir, g_prep_file[i].name);
        FILE *fp = fopen(path, "rb");
        if (!fp) continue;
        size_t n = g_prep_file[i].size;
        uint8_t *raw = n >= 0x60 ? malloc(n + 128) : NULL, *buf = raw ? raw + 16 : NULL;
        if (buf && fread(buf, 1, n, fp) == n && g32((uint64_t)(uintptr_t)buf) == 0x48534E42u) {
            pdbg_file(buf, n, i, "queue");
            t_walk_f = i;
            int nj = 0, nv = cont_walk((uint64_t)(uintptr_t)buf, (uint64_t)n, i < g_prep_keep ? -1 : -2, &nj, 0);
            t_walk_f = -1;
            if (nv < 0) g_prep_bad++; else g_prep_vars += nv;
        }
        free(raw);                                  /* the jobs hold their own copy of the code */
        fclose(fp);
        g_prep_read = oi + 1;
        if (i == g_prep_keep - 1) {                /* the containers made into memory alone, so that their end is in the log */
            EnterCriticalSection(&g_sh_lock);
            while (g_pq_done < g_pq_queued && !g_m4_quit) SleepConditionVariableCS(&g_sh_cv, &g_sh_lock, 100);
            LeaveCriticalSection(&g_sh_lock);
            prep_line("the containers made into memory (the largest first) are done");
        }
        EnterCriticalSection(&g_sh_lock);          /* not more than 600 copies of code waiting */
        while (g_pq_queued - g_pq_done > 600 && !g_m4_quit) {
            SleepConditionVariableCS(&g_sh_cv, &g_sh_lock, 200);
            if (tk() - last > 10 * fq.QuadPart) { last = tk(); LeaveCriticalSection(&g_sh_lock); prep_line("progress"); EnterCriticalSection(&g_sh_lock); }
        }
        LeaveCriticalSection(&g_sh_lock);
    }
    EnterCriticalSection(&g_sh_lock);
    while (g_pq_done < g_pq_queued && !g_m4_quit) {
        SleepConditionVariableCS(&g_sh_cv, &g_sh_lock, 200);
        if (tk() - last > 10 * fq.QuadPart) { last = tk(); LeaveCriticalSection(&g_sh_lock); prep_line("progress"); EnterCriticalSection(&g_sh_lock); }
    }
    int whole = g_pq_done == g_pq_queued && g_prep_read == todo;
    LeaveCriticalSection(&g_sh_lock);
    {   /* TEST ONLY, SSBU_VK_PREP_END_AT=<frame>: the end below is held back until that game frame (to place it in a fight or a loading screen) */
        LONG64 at = getenv("SSBU_VK_PREP_END_AT") ? atoll(getenv("SSBU_VK_PREP_END_AT")) : 0;
        while (whole && at > 0 && nvn_front_frame_next() < at && !g_m4_quit) Sleep(5);
        while (whole && at < 0 && g_battle_frames < -at && !g_m4_quit) Sleep(1);      /* a negative value: that many battle frames after the first one */
        if (g_m4_quit && at) whole = 0;
    }
    g_prep_t1 = tk();
    printf("nvn_vk_prep: into the cache only: %lld stage variants (%lld read from a record of an earlier run, the others translated now), %lld stage libraries compiled and released, %lld met again in a later variation, %lld left to the game's own path (already handed over); worker time: %.0f s stages, %.0f s libraries; at most %d workers at a time (%d in a fight)\n",
           (long long)g_prep_stages, (long long)g_prep_fromrec, (long long)g_prep_libs, (long long)g_prep_dup, (long long)g_prep_had, (double)g_prep_tr_tk / (double)fq.QuadPart, (double)g_prep_lib_tk / (double)fq.QuadPart, g_prep_cap, g_prep_fight_cap);
    if (g_prep_loadall) g_prep_urgent = 0;
    if (whole && g_prep_marked) { g_prep_state = 2; prep_line(g_prep_loadall ? "FINISHED: every container of the game's data is in memory (shader_load = start)" : "FINISHED (the containers kept in memory; the rest was prepared by an earlier run)"); }
    else if (whole) {
        g_prep_state = 2;
        prep_line("FINISHED: every stage of every container of the game's data is made");
        /* session 12: NOT saved here any more (see pcache_save_at: this thread serialising the live cache during play was the
         * owner's freeze). The render thread writes cache and marker inside the next held loading screen, or the exit path does. */
        if (getenv("SSBU_VK_PCSAVE") && !strcmp(getenv("SSBU_VK_PCSAVE"), "prep")) pcache_save_at(2, 1);
        else InterlockedExchange(&g_pcsave_want, 1);
        printf("nvn_vk_prep: %d containers not understood; frames of a fight that passed while the preparation ran: %lld; %s\n", g_prep_bad, (long long)g_prep_fight_frames,
               g_pcsave_want ? "the pipeline cache and the marker are written inside the next held loading screen or at exit (not by this thread during play)" : "pipeline cache written by this thread at once (SSBU_VK_PCSAVE=prep)");
        fflush(stdout);
    } else prep_line("STOPPED before its end (the game is closing)");
    return 0;
}
/* SSBU_VK_SWEEP_LOG=1 (a measurement, off by default): WHEN do a container's bytes arrive in the game's memory? Every 2 s a
 * thread looks at the first words of every committed, writable 4 KB step of the process (ReadProcessMemory: memory given
 * back meanwhile is a failed call, not a fault) and prints each container header the first time it is seen at an address. */
static DWORD WINAPI sweep_main(void *arg) {
    static struct { uint64_t a; uint32_t size; } seen[4096];
    int nseen = 0;
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    HANDLE me = GetCurrentProcess();
    (void)arg;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    while (!g_m4_quit) {
        Sleep(2000);
        LONG64 t0 = tk();
        long long steps = 0, frame0 = nvn_front_frame_next();
        int fresh = 0;
        uint64_t a = 0x10000;
        MEMORY_BASIC_INFORMATION mi;
        while (a < 0x7ffffffe0000ull && VirtualQuery((const void *)(uintptr_t)a, &mi, sizeof mi) && !g_m4_quit) {
            uint64_t lo = (uint64_t)(uintptr_t)mi.BaseAddress, hi = lo + mi.RegionSize;
            if (mi.State == MEM_COMMIT && mi.Protect == PAGE_READWRITE && mi.Type != MEM_IMAGE && (lo >> 28) != 0x710)
                for (uint64_t p = (lo + 0xfff) & ~0xfffull; p + 0x40 <= hi; p += 0x1000) {
                    uint32_t hd[8];
                    SIZE_T got = 0;
                    steps++;
                    if (!ReadProcessMemory(me, (const void *)(uintptr_t)p, hd, 32, &got) || got != 32) break;
                    if (hd[0] != 0x48534E42u || (hd[3] & 0xffff) != 0xFEFFu || hd[7] < 0x60 || hd[7] > (64u << 20)) continue;
                    int k;
                    for (k = 0; k < nseen; k++) if (seen[k].a == p && seen[k].size == hd[7]) break;
                    if (k < nseen || nseen == 4096) continue;
                    seen[nseen].a = p; seen[nseen++].size = hd[7];
                    fresh++;
                    if (hd[7] >= (256u << 10)) printf("nvn_vk_sweep: a container of %u KB is in memory at %llx, first seen by the sweep that began at frame %lld (%s)\n", hd[7] >> 10, (unsigned long long)p, frame0, fight_recent() ? "near a fight" : "no fight");
                }
            a = hi;
        }
        if (fresh) { printf("nvn_vk_sweep: sweep from frame %lld: %d new container headers (%d so far), %lld steps of 4 KB read in %.0f ms\n", frame0, fresh, nseen, steps, (double)(tk() - t0) * 1000.0 / (double)fq.QuadPart); fflush(stdout); }
    }
    return 0;
}
static void prep_start(void) {
    const char *e = getenv("SSBU_VK_PREP");
    if (getenv("SSBU_VK_SWEEP_LOG") && atoi(getenv("SSBU_VK_SWEEP_LOG"))) CloseHandle(CreateThread(NULL, 0, sweep_main, NULL, 0, NULL));
    int on = e ? atoi(e) != 0 : (D.has_gpl && gpl_sep());
    if (getenv("SSBU_VK_PREP_FIGHT")) g_prep_fight_cap = atoi(getenv("SSBU_VK_PREP_FIGHT"));
    { int live = g_pw_nthread < g_pw_play ? g_pw_nthread : g_pw_play; g_prep_cap = live > 1 ? live / 2 : 1; }      /* the workers that stay in play */
    if (getenv("SSBU_VK_PREP_WORKERS") && atoi(getenv("SSBU_VK_PREP_WORKERS")) > 0) g_prep_cap = atoi(getenv("SSBU_VK_PREP_WORKERS"));
    if (getenv("SSBU_VK_PREP_KEEP")) g_prep_keep = atoi(getenv("SSBU_VK_PREP_KEEP"));
    /* session 14: VK_KEYS_VERSION = the version of what feeds the driver's keys besides the shader text: the library layout
     * (the one-layout sets: 66 buffers, 128 samplers) and the dynamic-state list. RAISE IT when either changes: every stage
     * library then misses in the driver's cache, and without a new marker name the old marker would suppress the preparation.
     * Version 1 keeps the marker name of sessions 10-13 (no "_k" part), so a PC prepared before today is not prepared again. */
#define VK_KEYS_VERSION 1
    char kv[16] = "";
    if (VK_KEYS_VERSION > 1) snprintf(kv, sizeof kv, "_k%d", VK_KEYS_VERSION);
    if (area_on() && !kv[0]) {      /* E056: _vl<hash of vertex_layouts.txt>: a new layout table (tools/54) = every container is looked at once more */
        char lp[300]; snprintf(lp, sizeof lp, "%s/vertex_layouts.txt", getenv("SSBU_VK_CONTAINERS") ? getenv("SSBU_VK_CONTAINERS") : "cache/vk_containers2");      /* as prep_main (g_prep_dir is not set yet here) */
        FILE *lf = fopen(lp, "rb"); uint64_t lh = 0xcbf29ce484222325ULL; char lb[4096]; size_t ln;
        while (lf && (ln = fread(lb, 1, sizeof lb, lf)) > 0) lh = fnv(lh, lb, ln);
        if (lf) fclose(lf);
        snprintf(kv, sizeof kv, "_pack_vl%06x", (unsigned)(lh & 0xFFFFFF));
    }      /* 2026-12-08 E056: _vl = the vertex layout versions (vertex_layouts.txt); every container is looked at again once */      /* Splat2nRecomp: the area / pack mode's first-start list has a marker of its own (2026-12-07: "_pack", the start pack replaced common.txt) */      /* Splat2nRecomp: the area mode's first-run list has a marker of its own (not the full preparation's) */
    snprintf(g_prep_marker, sizeof g_prep_marker, "%s/prepared_v%u%s_s%d_%s_%04x_%04x_%08x.txt", vkc_dir(), MX_VK_VERSION, kv, RS_TR ? 1 : 0, D.has_gpl && gpl_sep() ? "lib" : D.has_vids ? "nolib" : "novi" /* a pass without libraries (SSBU_VK_PREP=1, run s10n0) must not make a later run with libraries skip theirs */, (unsigned)V.props.vendorID, (unsigned)V.props.deviceID, (unsigned)V.props.driverVersion);
    if (on && GetFileAttributesA(g_prep_marker) != INVALID_FILE_ATTRIBUTES && !(e && atoi(e) == 2)) {
        /* 2026-10-16, the owner's order ("all of them during the white screen at the start, with a small loading screen"):
         * graphics.ini shader_load = start (default; SSBU_VK_LOAD_AT_START=0/1 wins, SSBU_VK_PREP_KEEP=<n> too): EVERY
         * container is made into memory from the records of the earlier run (stage + library kept, the libraries are
         * pipeline-cache hits), all of them marked announced, so a pool laid at a loading screen queues nothing; the game's
         * first present waits for the end behind the "LOADING SHADERS" screen (prep_first_hold). */
        const char *la = getenv("SSBU_VK_LOAD_AT_START");
        g_prep_loadall = la ? atoi(la) != 0 : gfx_options()->shader_load == 0;
        if (g_prep_loadall && !getenv("SSBU_VK_PREP_KEEP")) g_prep_keep = PREP_MAX_FILES; else g_prep_loadall = 0;
        printf("nvn_vk_prep: every container of the game's data was prepared for this GPU and driver by an earlier run (%s): %s (SSBU_VK_PREP=2 does everything again)\n", g_prep_marker,
               g_prep_loadall ? "shader_load = start: ALL of them are made into memory now, from their records, before the game's first frame" : g_prep_keep > 0 ? "only the container(s) kept in memory (SSBU_VK_PREP_KEEP) are made again, from their records" : "shader_load = loading: each is made at its loading screen");
        g_prep_marked = 1;
        /* session 11: the thread still runs: it makes the INDEX (hashing, under a second), so that a container is announced
         * whole at its loading screen on every start; it queues nothing (before: no thread, so no index, on a marked start) */
    }
    /* Splat2nRecomp 2026-12-06: with handover off (SSBU_VK_HANDOVER=0) the preparation still runs when SSBU_VK_PREP is set: it
     * needs only the workers. Its index is used only by the handover and the container scan, so a start already prepared
     * makes nothing (no index, no shader_load = start: Splatoon 2's 22k stage libraries would be cache hits of ~46 ms each). */
    if (on && !g_m4_on && e && atoi(e)) {
        if (area_on()) { extern void (*volatile rt_fs_open_hook)(const char *); rt_fs_open_hook = area_file_opened; }      /* from now: file opens are buffered until prep_main has its lists */
        if (g_prep_marked) {
            g_prep_loadall = 0; g_prep_keep = 0;
            if (!area_on()) { printf("nvn_vk_prep: prepared earlier (%s); handover off: nothing to make at this start\n", g_prep_marker); return; }
            printf("nvn_vk_prep: first-run list prepared earlier (%s); area mode: the index is made (no stage), containers are prepared at their loading\n", g_prep_marker);
        }
        g_prep_thread = CreateThread(NULL, 0, prep_main, NULL, 0, NULL);
        return;
    }
    if (!on || !g_m4_on) { printf("nvn_vk_prep: the preparation of every container is off (%s)\n", e ? "SSBU_VK_PREP=0" : "no stage libraries: SSBU_VK_GPL is not 2 or the driver lacks VK_EXT_graphics_pipeline_library"); return; }
    g_prep_thread = CreateThread(NULL, 0, prep_main, NULL, 0, NULL);
}
/* `ssbu_vk1.exe --prepare-shaders [folder]` (boot.c): no game, no window, no Vulkan device. Every *.bnsh file of the folder
 * (tools_vk/bnsh_extract.py writes them from data.arc) is walked as the scan above walks a container in the game's memory
 * (file offsets instead of pointers) and its stages are translated on the workers: ..\cache\vk\stage and \spv are then
 * what a run finds when the game loads the container. Pipelines are NOT made here: they need the GPU and the pass a pair
 * is drawn in, which only a run knows (pipes.bin). */
int nvn_vk_prepare_shaders(const char *dir) {
    char pat[300], path[400];
    WIN32_FIND_DATAA fd;
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    LONG64 t0 = tk(), last = t0;
    int files = 0, bad = 0;
    long long vars = 0, jobs = 0;
    if (!dir) dir = "cache/vk_containers";
    g_offline = 1; g_game_tables = 0; g_cpredict = 0;
    InitializeCriticalSection(&g_sh_lock); InitializeCriticalSection(&g_gpl_lock);
    InitializeConditionVariable(&g_sh_cv); InitializeConditionVariable(&g_jq_cv);
    CreateDirectoryA("cache", NULL); CreateDirectoryA(vkc_dir(), NULL); CreateDirectoryA(vkc_file("spv"), NULL); CreateDirectoryA(vkc_file("stage"), NULL);
    {   HMODULE m = LoadLibraryA("splat_glslang.dll");
        g_glsl_to_spirv = m ? (void *)GetProcAddress(m, "ssbu_glsl_to_spirv") : NULL; g_spirv_free = m ? (void *)GetProcAddress(m, "ssbu_spirv_free") : NULL;
        if (!g_glsl_to_spirv || !g_spirv_free) { printf("prepare-shaders: splat_glslang.dll cannot be loaded (tools/17_build_glslang.bat makes it)\n"); return 2; }
    }
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    g_pw_nthread = (int)si.dwNumberOfProcessors > 16 ? 16 : (int)si.dwNumberOfProcessors;
    g_pw_gate = CreateEventA(NULL, TRUE, FALSE, NULL);
    g_pw_left = g_pw_nthread;
    for (int i = 0; i < g_pw_nthread; i++) g_pw_thread[i] = CreateThread(NULL, 0, pw_main, NULL, 0, NULL);
    snprintf(pat, sizeof pat, "%s/*.bnsh", dir);
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) { printf("prepare-shaders: no *.bnsh file in %s (run: python tools_vk/bnsh_extract.py)\n", dir); return 2; }
    do {
        snprintf(path, sizeof path, "%s/%s", dir, fd.cFileName);
        FILE *fp = fopen(path, "rb");
        if (!fp) continue;
        fseek(fp, 0, SEEK_END); long n = ftell(fp); fseek(fp, 0, SEEK_SET);
        uint8_t *buf = n >= 0x60 ? _aligned_malloc((size_t)n + 64, 4096) : NULL;
        if (buf && fread(buf, 1, (size_t)n, fp) == (size_t)n && g32((uint64_t)(uintptr_t)buf) == 0x48534E42u) {
            int nj = 0, nv = cont_walk((uint64_t)(uintptr_t)buf, (uint64_t)n, 0, &nj, 0);
            if (nv < 0) { bad++; printf("prepare-shaders: %s: not understood (no grsc block, or its variation array lies outside the file)\n", fd.cFileName); }
            else { vars += nv; jobs += nj; }
            files++;
        }
        if (buf) _aligned_free(buf);                /* the jobs hold their own copy of the code */
        fclose(fp);
        if (tk() - last > 2 * fq.QuadPart) { last = tk(); printf("prepare-shaders: %d containers read, %lld variations, %lld of %lld translated (%.0f s)\n", files, vars, (long long)g_bq_done, (long long)g_bq_queued, (double)(last - t0) / (double)fq.QuadPart); }
        EnterCriticalSection(&g_sh_lock);          /* not more than 4,000 copies of code waiting */
        while (g_bq_queued - g_bq_done > 4000) SleepConditionVariableCS(&g_sh_cv, &g_sh_lock, 200);
        LeaveCriticalSection(&g_sh_lock);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    EnterCriticalSection(&g_sh_lock);
    while (g_bq_done < g_bq_queued) {
        SleepConditionVariableCS(&g_sh_cv, &g_sh_lock, 500);
        if (tk() - last > 2 * fq.QuadPart) { last = tk(); printf("prepare-shaders: %d containers read, %lld variations, %lld of %lld translated (%.0f s)\n", files, vars, (long long)g_bq_done, (long long)g_bq_queued, (double)(last - t0) / (double)fq.QuadPart); }
    }
    g_m4_quit = 1;
    WakeAllConditionVariable(&g_jq_cv);
    LeaveCriticalSection(&g_sh_lock);
    WaitForMultipleObjects((DWORD)g_pw_nthread, g_pw_thread, TRUE, 60000);
    long long made = 0, failed = 0;
    for (int i = 0; i < 4096; i++) for (VStage *v = g_vstage[i]; v; v = v->next) { if (v->ok) made++; else failed++; }
    printf("prepare-shaders: done in %.0f s on %d threads: %d containers (%d not understood), %lld variations, %lld handed to the workers, %lld distinct stage variants ready in ../cache/vk (%lld could not be translated)\n",
           (double)(tk() - t0) / (double)fq.QuadPart, g_pw_nthread, files, bad, vars, jobs, made, failed);
    return bad || failed ? 1 : 0;
}
