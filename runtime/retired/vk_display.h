/* SPDX-License-Identifier: GPL-3.0-or-later
 * The game window and its Vulkan swapchain (vk_display.c). */
#ifndef VK_DISPLAY_H
#define VK_DISPLAY_H
#include <windows.h>
void vkdisp_present(const float rgba[4]);   /* one frame: clear to rgba, present (starts the window on first use) */
HWND vkdisp_window(void);
#endif
