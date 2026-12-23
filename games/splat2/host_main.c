/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2nRecomp host entry point (game-specific settings only; everything else is in runtime/).
 * Usage: splat2nrecomp.exe [--dll splat2_game.dll] [--elf dump\elf\main.elf] [--logs logs\run] [--phase 1|2] [--strict] [--lang en-US]
 * Paths default to the repo layout, relative to the current directory (run from the repo root). */
#include "gfx_options.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "hostrt.h"
#include "testing.h"
#include <float.h>
#include <xmmintrin.h>

int gamedll_load(const char *path);
int boot_run(int phase_limit);
void hle_libc_register(void);
void hle_os_register(void);
void hle_time_register(void);
void os_threads_register(void);
void hle_fs_register(void);
void register_nvn_imports(void);      /* runtime/nvn/nvn_stub.c: NVN entry points */
void register_display_imports(void);  /* runtime/nvn/display.c: nn::vi, the window */
void display_init(void);
void nvn_port_register(void);       /* runtime/nvn/nvn_port.c */
void hle_applet_register(void);
void hle_misc_register(void);
void hle_bcat_register(void);
void hle_audio_register(void);
void hle_pl_register(void);
void hle_fontll_register(void);
void hle_hid_register(void);


int main(int argc, char **argv) {
    /* E036 (2026-12-19): the save picker (Direct2D) can leave this thread's float state changed; the game's main thread
     * runs on it, and character creation's exposure came out 0 (black scene). Kept here, put back after the picker. */
    const unsigned fp_mxcsr0 = _mm_getcsr(), fp_cw0 = _controlfp(0, 0);
    { void testing_wait_parent(void); testing_wait_parent(); }       /* a Testing-tab restart: the previous run must be gone first */
    const char *dll = "build\\splat2\\bin\\splat2_game.dll";
    RtConfig cfg = {0};
    cfg.elf = "dump\\elf\\main.elf";
    cfg.sdk_elf = "dump\\elf\\sdk.elf";          /* nn::util sin/cos tables and float constants (data imports) */
    cfg.log_dir = "logs\\run";
    cfg.main_stack_size = 0x100000;              /* main.npdm: main thread stack */
    cfg.romfs = "dump\\romfs";
    cfg.dlc_romfs = "dump\\dlc_romfs";           /* Octo Expansion */
    cfg.save_dir = "saves\\splat2";              /* git-ignored; created on first mount */
    /* 2026-12-08, the BACKGROUND SHADER BUILDER: the save picker's shader panel starts this exe again with
     * SPLAT_SHADER_BUILDER=<group mask> (runtime/shader_builder.h): a hidden window and the Vulkan device, no game; the
     * preparation thread prepares the chosen groups (nvn_vk_m4.c bld_main) and ends the process itself. */
    if (!getenv("SSBU_VK_RS_ALWAYS")) _putenv_s("SSBU_VK_RS_ALWAYS", "1");      /* E063: one shader set for every render resolution (builder and game alike) */
    const char *bldm = getenv("SPLAT_SHADER_BUILDER");
    int builder = bldm && atoi(bldm) > 0;
    if (builder) {
        static const char *const be[][2] = {{"SSBU_WINDOW_HIDDEN", "1"}, {"SPLAT_HIDE", "1"}, {"SSBU_SHOW", "0"}, {"SSBU_VK_WATCHDOG", "0"}, {"SSBU_VK_PREWARM", "0"}, {"SSBU_VK_PREP", "1"}, {"SPLAT_PREP_AREA", "1"}, {"SSBU_TITLE", "Splat2nRecomp shader builder"}};
        for (int i = 0; i < (int)(sizeof be / sizeof be[0]); i++) _putenv_s(be[i][0], be[i][1]);
        cfg.log_dir = "logs\\shaders";
        /* 2026-12-08: the game's cap of 4 workers (driver cache-lock fights cost frame rate, runs 135-137) left the builder
         * at 2.7 of 16 threads busy. No game here: logical CPUs - 2 (4..12) workers, 4 giant stages at a time (6 = 14 GB,
         * 2026-12-06; the builder's memory limit catches more). SPLAT_BLD_WORKERS / SPLAT_PREP_BIG_PAR override. */
        {   const char *np = getenv("NUMBER_OF_PROCESSORS"), *bw = getenv("SPLAT_BLD_WORKERS");
            int n = bw && atoi(bw) > 0 ? atoi(bw) : (np ? atoi(np) : 6) - 2;
            if (!(bw && atoi(bw) > 0)) { if (n < 4) n = 4; if (n > 12) n = 12; }
            char v[16]; snprintf(v, sizeof v, "%d", n); _putenv_s("SSBU_VK_WORKERS", v);
            if (!getenv("SPLAT_PREP_BIG_PAR")) _putenv_s("SPLAT_PREP_BIG_PAR", "4");      /* 6 tried 2026-12-08: Octo giants ~3-4 GB each = 22 GB; 4 + the memory hold in bld_poll */
        }
    }
    {   /* M005: the save-slot screen (Play.bat sets SPLAT_PICKER=1) when no slot was named; closing it quits */
        const char *pk = getenv("SPLAT_PICKER"), *sv = getenv("SPLAT_SAVE");
        if (pk && atoi(pk) && !(sv && sv[0]) && !builder) {
            const char *splat2_save_picker(void);
            const char *slot = splat2_save_picker();
            { void gfx_options_reload(void); gfx_options_reload(); }      /* the launcher's Options may have changed graphics.ini */
            {   unsigned mx = _mm_getcsr(), cw = _controlfp(0, 0);      /* E036 */
                printf("E036 float state after the save picker: mxcsr %08x (start %08x), x87/crt control %08x (start %08x)%s\n", mx, fp_mxcsr0, cw, fp_cw0,
                       mx != fp_mxcsr0 || cw != fp_cw0 ? " -> put back" : "");
                _controlfp(fp_cw0, _MCW_EM | _MCW_RC | _MCW_DN); _mm_setcsr(fp_mxcsr0);
            }
            if (!slot || !slot[0]) return 0;
            char e[80]; snprintf(e, sizeof e, "SPLAT_SAVE=%s", slot); _putenv(e);
            SetEnvironmentVariableA("SPLAT_SAVE", slot);     /* also for a Testing-tab restart (child process) */
            int splat2_save_picker_start(void);
            /* the save's start menu (right-click / K / X): Octo Canyon (the Plaza manhole arrival), the Deepsea Metro
             * (central station) or the campaign kettle */
            static const char *const sc[4][2] = {{NULL, NULL}, {"World", "Fld_World01_Wld"}, {"CentralOcta", "Fld_CentralStation00_Octa_OctCnt"},
                                                 {"Mission", "Fld_CampaignKettle_Msn"}};
            int st = splat2_save_picker_start();
            if (st >= 1 && st <= 3) {
                char a[96], b[96];
                snprintf(a, sizeof a, "SPLAT_SCENE=%s", sc[st][0]); snprintf(b, sizeof b, "SPLAT_SCENE_MAP=%s", sc[st][1]);
                _putenv(a); _putenv(b);
                SetEnvironmentVariableA("SPLAT_SCENE", sc[st][0]); SetEnvironmentVariableA("SPLAT_SCENE_MAP", sc[st][1]);
                printf("save picker: start in %s (%s)\n", sc[st][0], sc[st][1]);
            }
        }
    }
    {   /* SPLAT_SAVE=<name> (Play.bat -Save <name>): save slot saves\<name> instead (testing.c; kept over Testing-tab restarts) */
        static char slot_dir[96]; const char *slot = testing_save_slot();
        if (slot[0]) { snprintf(slot_dir, sizeof slot_dir, "saves\\%s", slot); cfg.save_dir = slot_dir; printf("save slot: %s\n", slot_dir); }
    }
    cfg.language = "en-US";
    {   /* the dump is the European title 0100F8F0000A2000: its languages (Message/*_EU*.release.szs; NACP not extracted) */
        static const char *const eu[] = {"en-GB", "fr", "de", "it", "es", "nl", "ru", NULL};
        cfg.supported_languages = eu;
    }
    cfg.pl_font_header = 1;                      /* SDK 3.4.1: LoadFont(GetSharedFontAddress() + 8) */
    int phase = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--dll") && i + 1 < argc) dll = argv[++i];
        else if (!strcmp(argv[i], "--elf") && i + 1 < argc) cfg.elf = argv[++i];
        else if (!strcmp(argv[i], "--logs") && i + 1 < argc) cfg.log_dir = argv[++i];
        else if (!strcmp(argv[i], "--phase") && i + 1 < argc) phase = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--strict")) cfg.strict = 1;
        else if (!strcmp(argv[i], "--lang") && i + 1 < argc) cfg.language = argv[++i];
        else { fprintf(stderr, "unknown argument %s\n", argv[i]); return 1; }
    }
    {   /* 2026-12-19 (user's playthrough): the save slot this run plays, so the NEXT start of Splat2nRecomp.exe / Play.bat moves
         * this run's logs to logs\saves\<slot>\<start time>\ instead of deleting them */
        const char *slot = testing_save_slot();
        if (slot[0] && cfg.log_dir) {
            char p[260]; snprintf(p, sizeof p, "%s\\save_slot.txt", cfg.log_dir);
            FILE *f = fopen(p, "w"); if (f) { fputs(slot, f); fclose(f); }
        }
    }
    {   /* Splatoon 2 renderer defaults (2026-11-27, runs 135-141); a value already in the environment wins.
         * SSBU_VK_HANDOVER=0: no stage library for every program the game sets (Splatoon sets ~8000 per run; each amdvlk
         * cache hit costs ~46 ms). Only the vertex x fragment pairs recorded by earlier runs are made at start (~8 ms each,
         * ~1500), the rest at their first draw (look-ahead). Character creation: ~15 -> 23-36 fps, no draw-time holds.
         * (SSBU_VK_HANDOVER=new, runs 143-144: slower, ~7450 programs looked new every run, crash at exit: not used.)
         * SSBU_VK_PREWARM_WAIT_MS=3000 (was 15000 until 2026-12-08: pipes.bin grew to ~8900 = a 29 s wait): the first frame waits up to 3 s for those (~3 s on a warm cache) so the first
         * screens draw complete; a cold cache starts after 15 s and builds the rest in the background (draws skipped).
         * SSBU_VK_SCALE=0.6667: the scene at 1280x720 (Splatoon 2's own docked resolution) instead of 1080p. Run 147: character
         * creation ~32 -> ~55 fps; the AMD laptop GPU was the limit (55 ms GPU wait per frame at 1080p). SSBU_VK_SCALE=1 = 1080p.
         * SSBU_VK_PREP=1 (2026-12-06): the first start compiles EVERY shader stage of the game's data (3113 containers, ~22k
         * stages, written to cache/vk_containers2 by tools/51_bnsh_extract.py) behind a "PREPARING SHADERS NN %" screen,
         * then never again on this GPU + driver (marker in cache/vk). No container files: nothing happens. Off: SSBU_VK_PREP=0.
         * SPLAT_PREP_AREA=1 (same day, after a full pass looked like 1-2 h on the laptop): the first start makes only common.txt
         * (layouts, effects, Shader/, System/), each model's container is made when the game loads it (once per PC).
         * SPLAT_PREP_AREA=0 = everything at the first start. Stages over SPLAT_PREP_BIG=12288 bytes are left to their draw. */
        static const char *const def[][2] = {{"SSBU_VK_HANDOVER", "0"}, {"SSBU_VK_PREP", "1"}, {"SPLAT_PREP_AREA", "1"}};      /* 2026-12-07: MODE PACKS (tools/52_mode_packs.py): first start = pack_start.txt; Hero Mode / Octo Expansion packs all at once behind the hold screen the first time one of their levels loads; other areas still at their loading (nvn_vk_m4.c pack_queue) */
        for (int i = 0; i < (int)(sizeof def / sizeof def[0]); i++) if (!getenv(def[i][0])) _putenv_s(def[i][0], def[i][1]);
        /* 2026-12-10: SSBU_VK_PREWARM_WAIT_MS is no longer set here: the first frame waits for every listed pipeline
         * (E058, nvn_vk_m4.c prewarm_wait). SSBU_VK_SCALE is no longer forced either: graphics.ini resolution_scale (the
         * launcher's Options / the Esc menu's Video tab) decides. Once per install the old 1280x720 default is written
         * there, so nothing changes until the player picks another size. */
        {
            const GfxOptions *go = gfx_options();
            char mk[300]; snprintf(mk, sizeof mk, "%s", go->path);
            char *sl = strrchr(mk, '\\'); if (sl) sl[1] = 0; else mk[0] = 0;
            strncat(mk, "splat2_video_defaults_v1.txt", sizeof mk - strlen(mk) - 1);
            FILE *f = fopen(mk, "rb");
            if (f) fclose(f);
            else if (gfx_ini_set("resolution_scale", "0.6667") && (f = fopen(mk, "wb")) != NULL) {
                fputs("Splat2nRecomp: resolution_scale = 0.6667 (1280x720, the Switch's docked size) was written to graphics.ini once. Change it in Options > Video.\n", f);
                fclose(f);
                gfx_options_reload();
            }
        }
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    rt_stdout_async();
    printf("Splat2nRecomp (offline, single-player). Not affiliated with Nintendo.\n");
    if (!gamedll_load(dll)) return 1;
    runtime_init(&cfg);
    hle_libc_register();
    hle_os_register();
    hle_time_register();
    os_threads_register();
    hle_fs_register();
    register_nvn_imports();
    register_display_imports();
    nvn_port_register();
    hle_applet_register();
    hle_misc_register();
    hle_bcat_register();
    hle_audio_register();
    hle_pl_register();
    hle_fontll_register();
    hle_hid_register();
    display_init();
    if (builder) {                               /* the preparation thread runs bld_main and calls ExitProcess at its end */
        void __stdcall Sleep(unsigned long ms);   /* kernel32 (no windows.h in this file) */
        printf("shader builder: groups %d; the preparation thread does the work\n", atoi(bldm));
        for (;;) Sleep(1000);
    }
    { void splat2_diag_models_init(void); splat2_diag_models_init(); }   /* SPLAT_MODELDUMP=1 (test only, diag_models.c) */
    { void splat2_scene_jump_init(void); splat2_scene_jump_init(); }
    { void splat2_heap_fast_init(void); splat2_heap_fast_init(); }
    { void splat2_e087_watch_init(void); splat2_e087_watch_init(); }      /* E087 hunt (e087_watch.c, off unless SPLAT_E087_WATCH=1) */
    { void splat2_curve_fast_init(void); splat2_curve_fast_init(); }      /* Bezier length lookup, native (curve_fast.c, World 5 hub perf) */
    { void splat2_lookup_fast_init(void); splat2_lookup_fast_init(); }      /* a name lookup by list, native (lookup_fast.c, hub perf) */      /* the heap search behind every free, native (heap_fast.c, hub perf) */
    { void splat2_load_hold_init(void); splat2_load_hold_init(); }      /* the game's own loading screen kept while textures / shader jobs are pending (load_hold.c) */
    { void splat2_yaz0_fast_init(void); splat2_yaz0_fast_init(); }      /* native Yaz0 decoder: loads (yaz0_fast.c) */
    { void splat2_campaign_init(void); splat2_campaign_init(); }        /* campaign kettle card (campaign.c) */
    { void splat2_ink_scan_init(void); splat2_ink_scan_init(); }
    { void splat2_title_version_init(void); splat2_title_version_init(); }   /* title screen: "Splat2nRecomp Ver. x" (title_version.c) */
    { void splat2_prompt_font_init(void); splat2_prompt_font_init(); }   /* M003: the game's button prompts in the player's device (prompt_font.c) */
    { void splat2_save_snap_init(void); splat2_save_snap_init(); }        /* M005: plaintext save section per slot (save_snap.c) */
    { void splat2_offbat_init(void); splat2_offbat_init(); }
    { void splat2_offline_lobby_init(void); splat2_offline_lobby_init(); }              /* the Deca Tower lobby offline (offline_lobby.c) */
    { void splat2_cheats_init(void); splat2_cheats_init(); }              /* test cheats on the menu's Testing page (cheats.c) */          /* SPLAT_INKSCAN=<frame>: find the ink tank (ink_scan.c, test only) */       /* SPLAT_SCENE=<name>: scene jump (scene_jump.c) */
    return boot_run(phase);
}
