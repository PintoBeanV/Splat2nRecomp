/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2PC: the settings menu over the picture (ssbu-recomp U1, Dear ImGui) is not part of this port. Included by
 * nvn_vk_draw.c in place of the original nvn_vk_menu.c: the hooks it calls do nothing. */
const char *nvn_vk_device_name(void) { return V.props.deviceName; }
static void menu_vk_views_drop(void) {}
static void menu_vk_draw(uint32_t index) { (void)index; }
