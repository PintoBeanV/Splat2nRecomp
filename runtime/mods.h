/* SPDX-License-Identifier: GPL-3.0-or-later
 * Mod folders (F1, game-agnostic): mods\<folder>\romfs\... and mods\<folder>\dlc_romfs\... replace or add files of the
 * read-only game mounts (LayeredFS). mods\mods.ini keeps the order (top wins when two mods hold the same file) and
 * on/off; mods\<folder>\mod.ini may give name=, author=, version=, description=. The set in effect is fixed at start;
 * the menu (Mods tab) edits the saved list, which applies on the next start. */
#ifndef MODS_H
#define MODS_H
#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char folder[64];        /* folder name under mods\ (also the key in mods.ini) */
    char name[96];          /* mod.ini name= (else the folder name) */
    char author[64], version[32];
    char desc[512];
    int files;              /* files under romfs\ + dlc_romfs\ */
    int enabled;            /* saved setting (applies on the next start) */
    int active;             /* in effect in this run */
    int added;              /* folder appeared after the start (mods_rescan): applies on the next start */
    int hidden;             /* files of this mod that a higher, enabled mod also has (theirs win) */
    char hidden_by[64];     /* folder of the first such mod */
    char hidden_example[160];
} ModInfo;

/* host file (or folder) for <rest> ("Map/Fld_X.szs") of a read-only mount whose overlay subfolder is <sub> ("romfs" or
 * "dlc_romfs"): 1 with out (MAX_PATH) set when an active mod has it, highest priority first. */
int mods_resolve(const char *sub, const char *rest, char *out, int out_n);
/* calls fn(host_dir, ctx) for each active mod that has the folder <sub>\<rest>, highest priority first */
void mods_each_dir(const char *sub, const char *rest, void (*fn)(const char *host_dir, void *ctx), void *ctx);

/* menu side (one thread) */
int mods_count(void);
const ModInfo *mods_get(int i);
void mods_set_enabled(int i, int on);           /* saves mods.ini */
void mods_move(int i, int delta);               /* -1 up (higher priority), +1 down; saves mods.ini */
int mods_pending(void);                         /* 1 when the saved list differs from what this run uses */
void mods_rescan(void);                         /* pick up folders added or removed since the start */
int mods_applies_now(void);                     /* 1 before the game's first file lookup (a launcher): changes apply to this run */
const char *mods_root(void);                    /* full path of the mods folder */
void mods_log_summary(void);                    /* one line per active mod (called at the first mount) */

#ifdef __cplusplus
}
#endif
#endif
