/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splatoon 2: what each Switch control does in battle, shown beside it in the options menu (runtime/input_map.h). */
#include <stddef.h>
#include "input_map.h"

const char *input_game_hint(int t) {
    switch (t) {
    case IM_ZR: return "Shoot";
    case IM_ZL: return "Swim (squid form)";
    case IM_R: return "Sub weapon";
    case IM_B: return "Jump";
    case IM_A: return "Confirm";
    case IM_X: return "Map / Super Jump";
    case IM_Y: return "Reset camera";
    case IM_RS: return "Special";
    case IM_PLUS: return "Game menu";
    case IM_DUP: return "\"This way!\"";
    case IM_DDOWN: return "\"Booyah!\"";
    case IM_LUP: case IM_LDOWN: case IM_LLEFT: case IM_LRIGHT: return "Move";
    case IM_RUP: case IM_RDOWN: case IM_RLEFT: case IM_RRIGHT: return "Camera";
    }
    return NULL;
}
