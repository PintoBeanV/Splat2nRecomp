/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2PC host entry point (game-specific settings only; everything else is in runtime/).
 * Usage: splat2pc.exe [--dll splat2_game.dll] [--elf dump\elf\main.elf] [--logs logs\run] [--phase 1|2] [--strict] [--lang en-US]
 * Paths default to the repo layout, relative to the current directory (run from the repo root). */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "hostrt.h"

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
void hle_audio_register(void);
void hle_pl_register(void);
void hle_fontll_register(void);
void hle_hid_register(void);

int main(int argc, char **argv) {
    const char *dll = "build\\splat2\\bin\\splat2_game.dll";
    RtConfig cfg = {0};
    cfg.elf = "dump\\elf\\main.elf";
    cfg.sdk_elf = "dump\\elf\\sdk.elf";          /* nn::util sin/cos tables and float constants (data imports) */
    cfg.log_dir = "logs\\run";
    cfg.main_stack_size = 0x100000;              /* main.npdm: main thread stack */
    cfg.romfs = "dump\\romfs";
    cfg.dlc_romfs = "dump\\dlc_romfs";           /* Octo Expansion */
    cfg.save_dir = "saves\\splat2";              /* git-ignored; created on first mount */
    cfg.language = "en-US";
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
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("Splat2PC (offline, single-player). Not affiliated with Nintendo.\n");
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
    hle_audio_register();
    hle_pl_register();
    hle_fontll_register();
    hle_hid_register();
    display_init();
    { void splat2_diag_models_init(void); splat2_diag_models_init(); }   /* SPLAT_MODELDUMP=1 (test only, diag_models.c) */
    return boot_run(phase);
}
