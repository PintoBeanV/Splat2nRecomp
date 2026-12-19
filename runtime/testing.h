/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2nRecomp testing aids (game-agnostic): start scenes, the "save state" of the options menu's Testing tab.
 * The game layer reports the scenes the game knows (testing_set_scenes) and asks which one to start in
 * (testing_start_scene); the menu lists them, saves a start scene (<exe folder>\..\config\start_scene.txt) and restarts
 * the game into one (testing_restart: the same exe and command line, SPLAT_SCENE=<name>, then this process exits). */
#ifndef TESTING_H
#define TESTING_H
#ifdef __cplusplus
extern "C" {
#endif
/* game layer: the list (copied); the first n_main are normal scenes, the rest developer / test scenes */
void testing_set_scenes(const char *const *names, int n, int n_main);
int  testing_scene_count(int *n_main);
const char *testing_scene(int i);
/* SPLAT_SCENE if set (even empty: normal start), else the saved start scene, else NULL (the game's own choice) */
const char *testing_start_scene(void);
const char *testing_saved_scene(void);             /* config\start_scene.txt, "" when none */
void testing_save_scene(const char *name);         /* NULL or "" = remove (normal start) */
int  testing_restart(const char *scene);           /* 0 = could not start the new process (this one keeps running) */
/* save slot: SPLAT_SAVE=<name> (letters, digits, _ and - only), "" = the game's default save folder. The game layer
 * points its save folder at saves\<name>; the slot is inherited by testing_restart. */
const char *testing_save_slot(void);
void testing_wait_parent(void);                    /* first thing at start: waits for the run that restarted into this one */
/* Test toggles (e.g. cheats for testing) a game module registers; the menu's Testing page shows them as checkboxes. */
void testing_add_toggle(const char *label, const char *tip, volatile int *flag);
int  testing_toggle_count(void);
const char *testing_toggle(int i, const char **tip, volatile int **flag);
#ifdef __cplusplus
}
#endif
#endif
