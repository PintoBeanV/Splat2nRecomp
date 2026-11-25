/* SPDX-License-Identifier: GPL-3.0-or-later
 * Host side of the exe / game DLL split (see game_shim.c). Based on ssbu-recomp runtime/gamedll.c (GPL-3.0); this
 * version loads the DLL at run time (LoadLibrary), so the exe needs no import library and works with any game DLL.
 *
 * Every host file is compiled with
 *     -Dfn_table=(*game_fn_table_p) -Dfn_table_count=(*game_fn_table_count_p)
 *     -Ddyn_syms=(*game_dyn_syms_p) -Ddyn_sym_count=(*game_dyn_sym_count_p)
 * so the tables runtime.h declares become pointers into the DLL, filled in here. */
#include <stdio.h>
#include <windows.h>
#include "runtime.h"
#include "gamedll.h"

#undef fn_table
#undef fn_table_count
#undef dyn_syms
#undef dyn_sym_count
const FnEntry (*game_fn_table_p)[];
const int *game_fn_table_count_p;
const DynSym (*game_dyn_syms_p)[];
const int *game_dyn_sym_count_p;

int gamedll_load(const char *path) {
    HMODULE m = LoadLibraryA(path);
    if (!m) { fprintf(stderr, "cannot load the game DLL %s (error %lu)\n", path, GetLastError()); return 0; }
    int (*bind)(const GameHost *, GameTables *) = (int (*)(const GameHost *, GameTables *))(void *)GetProcAddress(m, "game_bind");
    if (!bind) { fprintf(stderr, "%s has no game_bind export\n", path); return 0; }
    GameHost h = {GAMEDLL_VERSION, call_indirect, host_import, guest_trap, guest_unimpl, guest_svc, stx_diag};
    GameTables t;
    if (bind(&h, &t) != GAMEDLL_VERSION) { fprintf(stderr, "%s was built for another runtime version (want %d)\n", path, GAMEDLL_VERSION); return 0; }
    game_fn_table_p = (const FnEntry (*)[])t.table;
    game_fn_table_count_p = t.table_count;
    game_dyn_syms_p = (const DynSym (*)[])t.syms;
    game_dyn_sym_count_p = t.sym_count;
    return 1;
}
