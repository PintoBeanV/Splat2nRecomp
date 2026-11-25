/* SPDX-License-Identifier: GPL-3.0-or-later
 * Linked into the game DLL together with the lifted objects. Ported from ssbu-recomp runtime/game_shim.c (GPL-3.0).
 * The lifted code is ~200 MB of objects that change only when the lifter changes; keeping it in a DLL means the
 * host runtime links in seconds. The DLL cannot import from the exe, so the host functions the lifted code calls
 * are forwarded through pointers the exe hands over once at start-up (gamedll.c). */
#include "runtime.h"
#include "gamedll.h"

static GameHost host;

void call_indirect(Ctx *c, uint64_t addr) { host.call_indirect(c, addr); }
void host_import(Ctx *c, int sym) { host.host_import(c, sym); }
void guest_trap(const char *what, uint64_t addr) { host.guest_trap(what, addr); }
void guest_unimpl(uint64_t pc, uint32_t insn, const char *what) { host.guest_unimpl(pc, insn, what); }
void guest_svc(Ctx *c, uint32_t number) { host.guest_svc(c, number); }
void stx_diag(Ctx *c, uint64_t a, uint64_t expected, uint64_t seen, uint64_t v, int bits) { host.stx_diag(c, a, expected, seen, v, bits); }

__declspec(dllexport) int game_bind(const GameHost *h, GameTables *t) {
    if (h->version != GAMEDLL_VERSION) return 0;
    host = *h;
    t->table = fn_table;
    t->table_count = &fn_table_count;
    t->syms = dyn_syms;
    t->sym_count = &dyn_sym_count;
    return GAMEDLL_VERSION;
}
