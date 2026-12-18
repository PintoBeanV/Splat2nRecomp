/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2PC offline battles: learned walk graph per stage (offbat_nav.c). */
#pragma once
#include <stdint.h>
int  nav_load(const char *stage);                  /* (re)load cache\offbat_nav\<stage>.nav; returns the node count */
void nav_save(void);
void nav_observe(int *last, const float *p);       /* a player sample: node + edge from *last; updates *last */
int  nav_node_at(const float *p);                  /* node of this cell or a near one, -1 = unknown ground */
void nav_pos(int i, float *out);
int  nav_count(void);
int  nav_degree(int i);
void nav_bad(int a, int b);                        /* got stuck going a -> b */
int  nav_path(int a, int b, int *path, int max);   /* A*: nodes after a; 0 = there, -1 = no known way */
int  nav_random(uint32_t *rng, int (*ok)(const float *p, void *u), void *u);
