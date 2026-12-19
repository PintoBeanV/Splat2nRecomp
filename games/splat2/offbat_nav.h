/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2nRecomp offline battles: learned walk graph per stage (offbat_nav.c). */
#pragma once
#include <stdint.h>
int  nav_load(const char *stage);                  /* (re)load cache\offbat_nav\<stage>.nav; returns the node count */
void nav_save(void);
void nav_observe(int *last, const float *p);       /* a player sample: node + edge from *last; updates *last */
int  nav_node_at(const float *p);                  /* node of this cell or a near one, -1 = unknown ground */
void nav_pos(int i, float *out);
int  nav_floor_in(const float *p, float lo, float hi);   /* a known floor in p's own cell column between lo and hi */
int  nav_ink(int i);                               /* its floor takes ink */
int  nav_climb(int a, int b);                       /* a -> b is a climb up an inkable wall */
int  nav_climb_dir(int a, float dx, float dz);     /* a climb out of a this way: its target node, else -1 */
int  nav_count(void);
int  nav_degree(int i);
void nav_bad(int a, int b);                        /* got stuck going a -> b */
void nav_stats(int *found, int *nofind);            /* A* searches that found a way / found none */
int  nav_path(int a, int b, int *path, int max);   /* A*: nodes after a; 0 = there, -1 = no known way */
int  nav_random(uint32_t *rng, int (*ok)(const float *p, void *u), void *u);
