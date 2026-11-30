/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2PC campaigns (2026-11-30, user design): tools/40_campaign_kettle.py adds a kettle to Octo Canyon's first area
 * (mods/_Splat2PC) whose destination map is "Fld_CampaignKettle_Msn". How the game moves through a kettle (tools/20
 * -KettleLog, user run 2026-11-30): at the scene change the stage record still holds the hub map; the destination is
 * copied in while the new scene is built. scene_jump.c asks splat2_campaign_kettle() at the new scene's first Env load
 * and at the map loader's name read, and splat2_campaign_return() at each scene change (the hub puts the player at the
 * kettle whose destination equals the level just left).
 * STEP 1 (now): proof of the hand-over: loads SPLAT_CAMPAIGN_TEST_MAP (default Mission 1, Fld_EasyHide00_Msn).
 * NEXT: open the campaign / level picker here and load the chosen campaign's hub or level. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KETTLE_MAP "Fld_CampaignKettle_Msn"     /* tools/40 MARK (game naming, so its card title is found) */

static char g_level[64];      /* the level the kettle started (empty: none) */

const char *splat2_campaign_kettle(const char *stage) {
    if (!stage || _stricmp(stage, KETTLE_MAP)) return NULL;
    const char *t = getenv("SPLAT_CAMPAIGN_TEST_MAP");
    const char *to = t && *t ? t : "Fld_EasyHide00_Msn";
    snprintf(g_level, sizeof g_level, "%s", to);
    printf("campaign: kettle entered -> %s (step 1 test)\n", to); fflush(stdout);
    return to;
}

/* at a scene change: leaving the kettle's level for the hub -> the kettle's name, so the player comes out of it */
const char *splat2_campaign_return(const char *stage, const char *to_scene) {
    if (!g_level[0] || !stage || _stricmp(stage, g_level)) return NULL;
    if (!to_scene || _stricmp(to_scene, "World")) return NULL;     /* a retry reloads the level: keep it */
    g_level[0] = 0;
    return KETTLE_MAP;
}
