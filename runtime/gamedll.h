/* SPDX-License-Identifier: GPL-3.0-or-later
 * Interface between the host exe and the game DLL (game_shim.c in the DLL, gamedll.c in the exe). */
#ifndef RECOMP_GAMEDLL_H
#define RECOMP_GAMEDLL_H
#include "runtime.h"

#define GAMEDLL_VERSION 1

typedef struct {
    int version;
    void (*call_indirect)(Ctx *, uint64_t);
    void (*host_import)(Ctx *, int);
    void (*guest_trap)(const char *, uint64_t);
    void (*guest_unimpl)(uint64_t, uint32_t, const char *);
    void (*guest_svc)(Ctx *, uint32_t);
    void (*stx_diag)(Ctx *, uint64_t, uint64_t, uint64_t, uint64_t, int);
} GameHost;

typedef struct {
    const FnEntry *table;
    const int *table_count;
    const DynSym *syms;
    const int *sym_count;
} GameTables;

#endif
