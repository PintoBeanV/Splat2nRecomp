/* SPDX-License-Identifier: GPL-3.0-or-later
 * Background shader builder (2026-12-08): the host's own exe started a second time with SPLAT_SHADER_BUILDER=<group mask>
 * and SPLAT_BLD_SHM=<mapping name>. It opens a hidden window + the Vulkan device, prepares the chosen shader groups into
 * the pipeline cache (runtime/nvn/nvn_vk_m4.c bld_main) and reports through this shared block. The menu that started it
 * (a game's own launcher screen) shows the progress and writes `cmd`. Game-agnostic: groups are "drawn before" (stages
 * this PC already drew: pipes.bin) + the store's pack lists (pack_start / pack_hero / pack_octo .txt).
 *
 * Resume: a container whose jobs are all done is listed (area_done.txt = whole; builder_done.txt "u" lines = its drawn
 * stages) only AFTER a pipeline-cache save that holds it, so a stop or a kill loses at most the work since the last save. */
#ifndef SHADER_BUILDER_H
#define SHADER_BUILDER_H
#include <stdint.h>

#define SB_MAGIC 0x53424C44u                     /* "SBLD" */
#define SB_NGROUP 5                              /* 0 drawn before, 1 game start, 2 Hero Mode, 3 Octo Expansion, 4 multiplayer & other modes (every container in no pack) */
enum { SB_RUN = 0, SB_PAUSE = 1, SB_STOP = 2 };  /* cmd, written by the menu */
enum { SB_STARTING, SB_READING, SB_PLANNING, SB_WORKING, SB_PAUSED, SB_SAVING, SB_DONE, SB_FAILED };      /* state */

typedef struct {
    volatile uint32_t magic;
    volatile int32_t cmd, state, groups;        /* groups: the mask the builder was started with */
    volatile int64_t wt_done[SB_NGROUP], wt_total[SB_NGROUP];       /* weights (about the driver's compile time) of this run */
    volatile int32_t files_done[SB_NGROUP], files_total[SB_NGROUP]; /* containers finished (this run and earlier ones) */
    volatile int32_t eta_s;                      /* time left for the chosen groups, seconds; -1 unknown */
    volatile int32_t nbig, big_kb[3], big_pct[3], big_s[3];         /* large stages being compiled now: size, % of their expected time (eased past 80 %), seconds so far */
    volatile int64_t stages;                     /* stage variants made by this run */
    volatile int32_t saves, last_save_s;         /* pipeline-cache saves done, seconds the last took */
    volatile int32_t mem_mb;                     /* the builder's private memory (over its limit: save, exit code 4, the menu restarts it) */
    char line[160];                              /* what it is doing now, for the screen */
} SbShared;

/* <cache folder>/shader_groups.txt (written by the builder at each save; read by the menu when no builder runs):
 *   "<group> <files_done> <files_total> <weight_left>" per line, group 0..SB_NGROUP-1 */
#endif
