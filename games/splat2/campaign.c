/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2PC campaigns (2026-11-30, user design): tools/40_campaign_kettle.py adds a kettle to Octo Canyon's first area
 * (mods/_Splat2PC) whose destination map is "Splat2PC_Campaigns". Entering it reserves the Mission scene with that name
 * in the stage record; scene_jump.c's scene-change probe asks splat2_campaign_kettle() what to load instead.
 * STEP 1 (now): proof of the hand-over: loads SPLAT_CAMPAIGN_TEST_MAP (default Mission 1, Fld_EasyHide00_Msn).
 * NEXT: open the campaign / level picker here and load the chosen campaign's hub or level. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KETTLE_MAP "Splat2PC_Campaigns"

const char *splat2_campaign_kettle(const char *stage) {
    if (!stage || _stricmp(stage, KETTLE_MAP)) return NULL;
    const char *t = getenv("SPLAT_CAMPAIGN_TEST_MAP");
    const char *to = t && *t ? t : "Fld_EasyHide00_Msn";
    printf("campaign: kettle entered -> %s (step 1 test)\n", to); fflush(stdout);
    return to;
}
