/* SPDX-License-Identifier: GPL-3.0-or-later
 * Input prompt glyphs (recomp-only addition, MODDED_FEATURES.md M003): Kenney Input Prompts 1.5 (CC0, www.kenney.nl).
 * Game-agnostic: maps a binding source (key, mouse, gamepad button or axis) or a Switch control to a glyph of one of
 * the pack's icon fonts. The fonts and their name maps are read at run time from <exe folder>\assets\kenney_input
 * (copied there by recompiler/build/link.py), so no codepoints are hard-coded. */
#ifndef INPUT_GLYPH_H
#define INPUT_GLYPH_H
#include <stddef.h>
#include <stdint.h>
#include "input_map.h"
#ifdef __cplusplus
extern "C" {
#endif

enum { GLYPH_KBM, GLYPH_XBOX, GLYPH_PS, GLYPH_SWITCH, GLYPH_NSET };
enum { GLYPH_STYLE_AUTO = -1 };          /* pad glyphs follow the connected gamepad's type; a style of GLYPH_KBM = keyboard prompts in game */

int  input_glyph_ready(void);                            /* 1 = the fonts were found (loads the maps once) */
const char *input_glyph_font(int set);                   /* TTF path, or NULL */
int  input_glyph_find(int set, const char *name, uint32_t *cp);      /* by the pack's glyph name ("xbox_button_a") */
int  input_glyph_pad_set(void);                          /* the glyph set used for gamepad sources now */
int  input_glyph_style(void);                            /* GLYPH_STYLE_AUTO or a forced GLYPH_XBOX / _PS / _SWITCH */
void input_glyph_set_style(int style);
int  input_src_glyph(ImSrc s, int *set, uint32_t *cp);   /* 1 = has a glyph */
int  input_target_glyph(int t, uint32_t *cp);            /* a Switch control (IM_*), in the Switch set */
/* The pack's glyph name for a source (pads drawn in pad_set, or the current pad set when pad_set < 0); NULL = none */
const char *input_src_glyph_name(ImSrc s, int pad_set, int *set, char *buf, size_t bufn);
int  input_glyph_prompt_set(void);                       /* the set for the game's own prompts: chosen style, else the pad's, else KBM */
uint32_t *input_glyph_image(int set, const char *name, int *w, int *h);      /* 0xAARRGGBB pixels (malloc'd) of the 128 px PNG */
int  input_pad_type(void);                               /* input_host.c: SDL_GamepadType of the open pad, 0 = none or unknown */

#ifdef __cplusplus
}
#endif
#endif
