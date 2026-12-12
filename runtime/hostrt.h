/* SPDX-License-Identifier: GPL-3.0-or-later
 * Host runtime interface (game-agnostic). Design follows OpenSmash-Ultimate/ssbu-recomp runtime/hostrt.h (GPL-3.0),
 * trimmed: no game build table, no rollback, no plugin hooks. Game specifics come in through RtConfig. */
#ifndef RECOMP_HOSTRT_H
#define RECOMP_HOSTRT_H

#include <stdio.h>
#include "runtime.h"

#define GUEST_BASE   0x7100000000ULL   /* main */
#define IMPORT_BASE  0x7300000000ULL   /* placeholder addresses for symbols of other modules (sdk) */
#define IMPORT_SLOT  256ULL
#define HOSTFN_BASE  0x7400000000ULL   /* placeholder addresses for host functions handed out at run time */

typedef void (*ImportFn)(Ctx *c);
typedef struct { const char *name; ImportFn fn; } ImportDef;

typedef struct {
    const char *elf;           /* main.elf (nso2elf layout: 3 PT_LOADs, file offset = vaddr + 0x1000) */
    const char *log_dir;       /* logs/<run>/ : summary.log, imports.log, unimplemented.txt, crash.txt */
    uint64_t main_stack_size;  /* from main.npdm */
    int strict;                /* 1: an import without a handler stops the run (exit 5) */
    const char *romfs;         /* host folder behind nn::fs::MountRom */
    const char *dlc_romfs;     /* host folder behind nn::fs::MountAddOnContent (NULL: no add-on content) */
    const char *save_dir;      /* host folder behind nn::fs::MountSaveData (created on demand) */
    const char *language;      /* the system language, e.g. "en-US" */
    const char *const *supported_languages;   /* the title's languages (its NACP), NULL-terminated; NULL: any. GetDesiredLanguage
                                                 returns the best of these for `language`, as the system does (en-US -> en-GB on a
                                                 title without American English) */
    int pl_font_header;           /* nn::pl: font address = 8-byte shared-memory header (older SDKs skip it), else plain TTF */
    const char *sdk_elf;       /* the game's sdk module as ELF (NULL: none): nn:: data imports (constant tables) get its bytes */
} RtConfig;

typedef struct {
    uint64_t image_size, text_size, ro_start, data_start;
    uint64_t rela, relasz, jmprel, pltrelsz, symtab, strtab, init_array, init_arraysz;
} MainLayout;
extern MainLayout g_main;
extern RtConfig g_cfg;
extern volatile int g_autopress_stop;                     /* hle_hid.c; set by hle_fs.c (SPLAT_AUTOPRESS_UNTIL) */

void runtime_init(const RtConfig *cfg);
void register_imports(const ImportDef *defs, int count);   /* by mangled name; unknown names are ignored (logged) */
uint64_t main_export(const char *name);                     /* guest address of a symbol main defines, 0 if none */
uint64_t hostfn_address(const char *name, ImportFn fn);
const char *hostfn_current_name(void);                       /* name of the host function running on this thread ("?") */
unsigned long long hostfn_current_calls(void);               /* its call count so far */
uint64_t ga(uint64_t addr_13_0_4);                           /* ported ssbu-recomp code: SSBU addresses; 0 here (nvn/nvn_port.c) */
#define GA(a) ga(a)     /* guest-callable address for a host function */
void call_guest(Ctx *c, uint64_t addr);
uint64_t guest_function_of(uint64_t host_rip);
void rt_watch_arm(uint64_t host_addr, uint64_t len, int hits);   /* diagnostic write watchpoint, logs to rt.log "watch" */
Ctx *current_ctx(void);
void set_current_ctx(Ctx *c);

/* logging: summary.log gets warnings and errors; every line carries the guest function when there is one */
void rt_log(const char *chan, const char *fmt, ...);        /* info: channel log only */
void rt_warn(const char *chan, const char *fmt, ...);       /* + summary.log + stderr */
void report_and_exit(int code);                             /* writes unimplemented.txt, import counts, exits */
void rt_at_exit(void (*fn)(const char *log_dir));            /* called by report_and_exit, in order */
void *rt_import_data(const char *name);                     /* placeholder memory of a data import, to fill */
void rt_write_hang(void);                                   /* hang.txt: thread samples + import ring */
extern Ctx *g_main_ctx;                                     /* boot.c: the guest main thread's context */
/* Diagnostic: call fn(c) before the import handler whenever an import is called with return address lr (up to 4 probes) */
void rt_set_import_probe(uint64_t lr, void (*fn)(Ctx *c));
/* Diagnostic: call fn(c, target) before every indirect call (blr) with return address lr (up to 4 probes) */
void rt_set_call_probe(uint64_t lr, void (*fn)(Ctx *c, uint64_t target));
int rt_replace_indirect(uint64_t addr, void (*fn)(Ctx *c));    /* indirect calls to addr run fn instead; 0 = unknown function */
void (*rt_hook_indirect(uint64_t addr, void (*fn)(Ctx *c)))(Ctx *c);   /* as above; returns the previous function (NULL = unknown) */
int rt_replace_direct(uint64_t addr, void (*fn)(Ctx *c));      /* ALL calls to addr (direct ones too) run fn; the original is gone; 0 = unknown */
void (*rt_hook_direct(uint64_t addr, void (*fn)(Ctx *c)))(Ctx *c);   /* as above, returns a callable copy of the original (NULL: not hookable) */
void (*rt_guest_fn(uint64_t addr))(Ctx *c);                         /* the lifted function at addr, NULL = unknown */
void os_dump_regs(FILE *f);                                 /* os_threads.c: E018 registers + list probe */
void os_dump_threads(FILE *f);                              /* os_threads.c */

int rt_guest_backtrace(char *buf, size_t n);      /* the guest call chain (frame pointers) of the current thread, for logs */
int rt_guest_called_from(uint64_t ret, int depth);      /* return address in the guest call chain (cheap) */
void rt_stdout_async(void);                       /* stdout through a pipe + writer thread (printf off the hot path) */
#endif
